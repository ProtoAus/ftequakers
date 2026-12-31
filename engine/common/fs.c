#include "quakedef.h"
#include "qkupdate.h"
#include "netinc.h"

//#define com_gamedir com__gamedir

#include <ctype.h>
#include <limits.h>
#ifdef __linux__
#include <sys/stat.h>
#include <errno.h>
#if defined(HAVE_CLIENT) && defined(__linux__) && !defined(ANDROID) && !defined(FTE_TARGET_WEB)
#include <fcntl.h>
#include <spawn.h>
#define FS_LOCAL_GOLDSRC_IMPORT
#endif
#elif (defined(__unix__) || defined(__apple__)) && !defined(ANDROID)
#include <sys/stat.h>	//FTESurf Patch 1739: FS_SteamClientRoot
#endif

#include "fs.h"
#include "shader.h"
#ifdef _WIN32
#include "winquake.h"
#endif
#ifdef __unix__
#include <errno.h>
#include <unistd.h>	//fsync, FTESurf Patch 2727
#endif



#ifdef FTE_TARGET_WEB	//for stuff that doesn't work right...
#define FORWEB(a,b) a
#else
#define FORWEB(a,b) b
#endif

static char *vidfilenames[] =	//list of filenames to check to see if graphics stuff needs reloading on filesystem changes
{
	"gfx.wad",
	"gfx/conback.lmp"/*q1*/,"gfx/menu/conback.lmp"/*h2*/,"pics/conback.pcx"/*q2*/,	//misc stuff
	"gfx/palette.lmp", "pics/colormap.pcx",
	"gfx/conchars.png",	//conchars...
	"fonts/qfont.kfont", "gfx/mcharset.lmp",	//menu fonts
};


#if !defined(HAVE_LEGACY) || !defined(HAVE_CLIENT)
	#define ZFIXHACK
#elif defined(ANDROID) //on android, these numbers seem to be generating major weirdness, so disable these.
	#define ZFIXHACK
#elif defined(FTE_TARGET_WEB) //on firefox (but not chrome or ie), these numbers seem to be generating major weirdness, so tone them down significantly by default.
	#define ZFIXHACK "set r_polygonoffset_submodel_offset 1\nset r_polygonoffset_submodel_factor 0.05\n"
#else	//many quake maps have hideous z-fighting. this provides a way to work around it, although the exact numbers are gpu and bitdepth dependant, and trying to fix it can actually break other things.
	#define ZFIXHACK "set r_polygonoffset_submodel_offset 25\nset r_polygonoffset_submodel_factor 0.05\n"
#endif

/*ezquake cheats and compat*/
#define EZQUAKECOMPETITIVE "set ruleset_allow_fbmodels 1\nset sv_demoExtensions \"\"\n"
/*quake requires a few settings for compatibility*/
#define QRPCOMPAT "set cl_cursor_scale 0.2\nset cl_cursor_bias_x 7.5\nset cl_cursor_bias_y 0.8\n"
#define QUAKESPASMSUCKS "set mod_h2holey_bugged 1\n"
#define QUAKEOVERRIDES "set sv_listen_nq 2\nset v_gammainverted 1\nset cl_download_mapsrc \"https://maps.quakeworld.nu/all/\"\nset con_stayhidden 0\nset allow_download_pakcontents 2\nset allow_download_refpackages 0\nset r_meshpitch -1\nr_sprite_backfacing 1\nset sv_bigcoords \"\"\nmap_autoopenportals 1\n"  "sv_port "STRINGIFY(PORT_QWSERVER)" "STRINGIFY(PORT_NQSERVER)"\n" ZFIXHACK EZQUAKECOMPETITIVE QUAKESPASMSUCKS
#define QCFG "//schemes quake qw\n"   QUAKEOVERRIDES "set com_parseutf8 0\n" QRPCOMPAT
#define EZCFG "//mainconfig config\n" QCFG "fps_preset fast\n"
#define KEXCFG "//schemes quake_r2\n" QUAKEOVERRIDES "set com_parseutf8 1\nset campaign 0\nset net_enable_dtls 1\nset sv_mintic 0.016666667\nset sv_maxtic $sv_mintic\nset cl_netfps 60\n"
/*NetQuake reconfiguration, to make certain people feel more at home...*/
#define NQCFG "//disablehomedir 1\n//mainconfig ftenq\n" QCFG "cfg_save_auto 1\nfps_preset nq\nset cl_loopbackprotocol auto\ncl_sbar 1\nset plug_sbar 0\nset sv_port "STRINGIFY(PORT_NQSERVER)"\ncl_defaultport "STRINGIFY(PORT_NQSERVER)"\nset m_preset_chosen 1\nset vid_wait 1\nset cl_demoreel 1\n"
#define SPASMCFG NQCFG "fps_preset builtin_spasm\nset cl_demoreel 0\ncl_sbar 2\nset gl_load24bit 1\n"
#define FITZCFG NQCFG "fps_preset builtin_spasm\ncl_sbar 2\nset gl_load24bit 1\n"
#define TENEBRAECFG NQCFG "fps_preset builtin_tenebrae\n"
//nehahra has to be weird with its extra cvars, and buggy fullbrights.
#define NEHCFG QCFG "set nospr32 0\nset cutscene 1\nalias startmap_sp \"map nehstart\"\nr_fb_bmodels 0\nr_fb_models 0\n"
/*stuff that makes dp-only mods work a bit better*/
#define DPCOMPAT QCFG "gl_specular 1\nset _cl_playermodel \"\"\n set dpcompat_set 1\ndpcompat_console 1\nset dpcompat_corruptglobals 1\nset vid_pixelheight 1\nset dpcompat_set 1\nset dpcompat_console 1\nset r_particlesdesc effectinfo\n"
/*nexuiz/xonotic has a few quirks/annoyances...*/
#define NEXCFG DPCOMPAT "cl_loopbackprotocol dpp7\nset sv_listen_dp 1\nset sv_listen_qw 0\nset sv_listen_nq 0\nset dpcompat_nopreparse 1\nset sv_bigcoords 1\nset sv_maxairspeed \"30\"\nset sv_jumpvelocity 270\nset sv_mintic \"0.01\"\ncl_nolerp 0\n"
#define XONCFG NEXCFG "set qport $qport_\ncom_parseutf8 1\npr_fixbrokenqccarrays 2\nset pr_csqc_memsize 64m\nset pr_ssqc_memsize 96m\n"
/*some modern non-compat settings*/
#define DMFCFG "set com_parseutf8 1\npm_airstep 1\nsv_demoExtensions 1\n"
/*set some stuff so our regular qw client appears more like hexen2. sv_mintic must be 0.015 to 'fix' the ravenstaff so that its projectiles don't impact upon each other, or even 0.05 to exactly match the hardcoded assumptions in obj_push. There's maps that depend on a low framerate via waterjump framerate-dependance too.*/
#define HEX2CFG "//schemes hexen2\n" "set v_gammainverted 1\nset com_parseutf8 -1\nset gl_font gfx/hexen2\nset in_builtinkeymap 0\nset_calc cl_playerclass int (random * 5) + 1\nset cl_forwardspeed 200\nset cl_backspeed 200\ncl_sidespeed 225\nset sv_maxspeed 640\ncl_run 0\nset watervis 1\nset r_lavaalpha 1\nset r_lavastyle -2\nset r_wateralpha 0.5\nset sv_pupglow 1\ngl_shaftlight 0.5\nsv_mintic 0.05\nset r_meshpitch -1\nset r_meshroll -1\nr_sprite_backfacing 1\nset mod_warnmodels 0\nset cl_model_bobbing 1\nsv_sound_watersplash \"misc/hith2o.wav\"\nsv_sound_land \"fx/thngland.wav\"\nset sv_walkpitch 0\n"
/*yay q2!*/
#define Q2CFG "//schemes quake2\n" "set com_protocolversion "STRINGIFY(PROTOCOL_VERSION_Q2)"\nset v_gammainverted 1\nset com_parseutf8 0\ncom_gamedirnativecode 1\nset sv_bigcoords 0\nsv_port "STRINGIFY(PORT_Q2SERVER)" "STRINGIFY(PORT_Q2EXSERVER)"\ncl_defaultport "STRINGIFY(PORT_Q2SERVER)"\n"	\
	"set r_replacemodels " IFMINIMAL("","md3 md5mesh")"\n"	\
	"set r_glsl_emissive 0\n" /*work around the _glow textures not being meant to glow*/
/*Q3's ui doesn't like empty model/headmodel/handicap cvars, even if the gamecode copes*/
#define Q3CFG "//schemes quake3\n" "set v_gammainverted 0\nset snd_ignorecueloops 1\nsetfl g_gametype 0 s\nset gl_clear 1\nset r_clearcolour 0 0 0\nset com_parseutf8 0\ngl_overbright "FORWEB("0","2")"\nseta model sarge\nseta headmodel sarge\nseta handicap 100\ncom_gamedirnativecode 1\nsv_port "STRINGIFY(PORT_Q3SERVER)"\ncl_defaultport "STRINGIFY(PORT_Q3SERVER)"\ncom_protocolversion 68\n"
//#define RMQCFG "sv_bigcoords 1\n"

#define HLCFG "plug_load ffmpeg\n"
#define HL2CFG "plug_load ode;plug_load hl2\n"

#ifndef UPDATEURL
	#ifdef HAVE_SSL
		#define UPDATEURL(g)	"/downloadables.php?game=" #g
	#else
		#define UPDATEURL(g)	NULL
	#endif
#endif

#define QUAKEPROT "FTE-Quake DarkPlaces-Quake"

typedef struct {
	const char *argname;	//used if this was used as a parameter.
	const char *exename;	//used if the exe name contains this
	const char *protocolname;	//sent to the master server when this is the current gamemode (Typically set for DP compat).
	const char *auniquefile[4];	//used if this file is relative from the gamedir. needs just one file

	const char *customexec;

	const char *dir[4];
	const char *poshname;		//Full name for the game.
	const char *downloadsurl;	//url to check for updates.
	const char *needpackages;	//package name(s) that are considered mandatory for this game to work.
	const char *manifestfile;	//contents of manifest file to use.
} gamemode_info_t;
static const gamemode_info_t gamemode_info[] = {
#ifdef GAME_SHORTNAME
	#ifndef GAME_PROTOCOL
	#define GAME_PROTOCOL			DISTRIBUTION
	#endif
	#ifndef GAME_IDENTIFYINGFILES
	#define GAME_IDENTIFYINGFILES	NULL	//
	#endif
	#ifndef GAME_DEFAULTCMDS
	#define GAME_DEFAULTCMDS		NULL	//doesn't need anything
	#endif
	#ifndef GAME_BASEGAMES
	#define GAME_BASEGAMES			"data"
	#endif
	#ifndef GAME_FULLNAME
	#define GAME_FULLNAME			FULLENGINENAME
	#endif
	#ifndef GAME_MANIFESTUPDATE
	#define GAME_MANIFESTUPDATE		NULL
	#endif

	{"-"GAME_SHORTNAME,		GAME_SHORTNAME,			GAME_PROTOCOL,					{GAME_IDENTIFYINGFILES}, GAME_DEFAULTCMDS, {GAME_BASEGAMES}, GAME_FULLNAME, NULL/*updateurl*/, NULL/*needpackages*/, GAME_MANIFESTUPDATE},
#endif
//note that there is no basic 'fte' gamemode, this is because we aim for network compatability. Darkplaces-Quake is the closest we get.
//this is to avoid having too many gamemodes anyway.

//mission packs should generally come after the main game to avoid prefering the main game. we violate this for hexen2 as the mission pack is mostly a superset.
//whereas the quake mission packs replace start.bsp making the original episodes unreachable.
//for quake, we also allow extracting all files from paks. some people think it loads faster that way or something.
#ifdef HAVE_LEGACY
	//cmdline switch exename    protocol name(dpmaster)  identifying file				exec     dir1       dir2    dir3       dir(fte)     full name
	//use rerelease behaviours if we seem to be running from that dir.
	{"-quake_rerel",NULL,		"FTE-QuakeRerelease",	{"QuakeEX.kpf"},				KEXCFG,	{"id1",							"*fte"},	"Quake Re-Release",					UPDATEURL(Q1)},
	//standard quake
	{"-quake",		"q1",		QUAKEPROT,				{"id1/pak0.pak","id1/quake.rc"},QCFG,	{"id1",		"qw",				"*fte"},	"Quake",							UPDATEURL(Q1)},
	//alternative name, because fmf file install names are messy when a single name is used for registry install path.
	{"-afterquake",	NULL,		"FTE-Quake",			{"id1/pak0.pak", "id1/quake.rc"},QCFG,	{"id1",		"qw",				"*fte"},	"AfterQuake",						UPDATEURL(Q1),	NULL},
	//netquake-specific quake that avoids qw/ with its nquake fuckups, and disables nqisms
	{"-netquake",	NULL,		QUAKEPROT,				{"id1/pak0.pak","id1/quake.rc"},NQCFG,	{"id1"},									"NetQuake",							UPDATEURL(Q1)},
	//common variant of fitzquake that includes its own special pak file in the basedir
	{"-spasm",		NULL,		QUAKEPROT,				{"quakespasm.pak"},				SPASMCFG,{"/id1"},									"FauxSpasm",						UPDATEURL(Q1)},
	//because we can. 'fps_preset spasm' is hopefully close enough...
	{"-fitz",		"nq",		QUAKEPROT,				{"id1/pak0.pak","id1/quake.rc"},FITZCFG,{"id1"},									"FauxFitz",							UPDATEURL(Q1)},
	//because we can
	{"-tenebrae",	NULL,		QUAKEPROT,				{"tenebrae/Pak0.pak","id1/quake.rc"},TENEBRAECFG,{"id1",				"tenebrae"},"FauxTenebrae",						UPDATEURL(Q1)},
	//for the luls
	{"-ezquake",	"ez",		"FTE-Quake",			{"id1/pak0.pak", "id1/quake.rc"},EZCFG,	{"id1",		"qw",				"*ezquake"},"ezFTE",							UPDATEURL(Q1),	NULL},

#if defined(Q2CLIENT) || defined(Q2SERVER)
	//list quake2 before q1 missionpacks, to avoid confusion about rogue/pak0.pak
	{"-quake2",		"q2",		"Quake2",				{"baseq2/pak0.pak"},			Q2CFG,	{"baseq2",						"*fteq2"},	"Quake II",							UPDATEURL(Q2)},
	//mods of the above that should generally work.
	{"-dday",		"dday",		"Quake2",				{"dday/pak0.pak"},				Q2CFG,	{"baseq2",	"dday",				"*fteq2"},	"D-Day: Normandy"},
#endif

	//quake's mission packs technically have their own protocol (thanks to stat_items). copyrights mean its best to keep them separate, too.
	{"-hipnotic",	"hipnotic",	"FTE-Hipnotic",			{"hipnotic/pak0.pak","hipnotic/gfx.wad"},QCFG,{"id1","qw",	"hipnotic",	"*fte"},	"Quake: Scourge of Armagon",		UPDATEURL(Q1)},
	{"-rogue",		"rogue",	"FTE-Rogue",			{"rogue/pak0.pak","rogue/gfx.wad"},QCFG,{"id1",		"qw",	"rogue",	"*fte"},	"Quake: Dissolution of Eternity",	UPDATEURL(Q1)},
	{"-dopa",		NULL,		QUAKEPROT,				{"dopa/pak0.pak"},				KEXCFG,	{"id1",		"qw",	"dopa",		"*fte"},	"Quake: Dimensions of the Past",	UPDATEURL(Q1)},
	{"-mg1",		NULL,		QUAKEPROT,				{"mga/pak0.pak"},				KEXCFG,	{"id1",		"qw",	"mg1",		"*fte"},	"Quake: Dimension of the Machine",	UPDATEURL(Q1)},

	//various quake-dependant non-standalone mods that require hacks
	//quoth needed an extra arg just to enable hipnotic hud drawing, it doesn't actually do anything weird, but most engines have a -quoth arg, so lets have one too.
	{"-quoth",		"quoth",	"FTE-Quake",			{"quoth/pak0.pak"},				QCFG,	{"id1",		"qw",	"quoth",	"*fte"},	"Quake: Quoth",						UPDATEURL(Q1)},
	{"-nehahra",	"nehahra",	"FTE-Quake",			{"nehahra/pak0.pak"},			NEHCFG,	{"id1",		"qw",	"nehahra",	"*fte"},	"Quake: Seal Of Nehahra",			UPDATEURL(Q1)},
	//various quake-based standalone mods.
	{"-librequake",	"librequake","LibreQuake",			{"lq1/pak0.pak","lq1/gfx.pk3","lq1/quake.rc"},QCFG,	{"lq1"},									"LibreQuake",			UPDATEURL(LQ)},
//	{"-nexuiz",		"nexuiz",	"Nexuiz",				{"nexuiz.exe"},					NEXCFG,	{"data",						"*ftedata"},"Nexuiz"},
//	{"-xonotic",	"xonotic",	"Xonotic",				{"data/xonotic-data.pk3dir",
//														 "data/xonotic-*data*.pk3"},	XONCFG,	{"data",						"*ftedata"},"Xonotic",							UPDATEURL(Xonotic)},
//	{"-spark",		"spark",	"Spark",				{"base/src/progs.src",
//														 "base/qwprogs.dat",
//														 "base/pak0.pak"},				DMFCFG,	{"base",								},	"Spark"},
//	{"-scouts",		"scouts",	"FTE-SJ",				{"basesj/src/progs.src",
//														 "basesj/progs.dat",
//														 "basesj/pak0.pak"},			NULL,	{"basesj",						        },	"Scouts Journey"},
//	{"-rmq",		"rmq",		"RMQ",					{NULL},							RMQCFG,	{"id1",		"qw",	"rmq",		"*fte"	},	"Remake Quake"},

#ifdef HEXEN2
	//hexen2's mission pack generally takes precedence if both are installed.
	{"-portals",	"h2mp",		"FTE-H2MP",				{"portals/hexen.rc",
														 "portals/pak3.pak"},			HEX2CFG,{"data1",	"portals",			"*fteh2"},	"Hexen II MP",						UPDATEURL(H2)},
	{"-hexen2",		"hexen2",	"FTE-Hexen2",			{"data1/pak0.pak"},				HEX2CFG,{"data1",						"*fteh2"},	"Hexen II",							UPDATEURL(H2)},
#endif

#if defined(Q3CLIENT) || defined(Q3SERVER)
	{"-quake3",		"q3",		"Quake3",				{"baseq3/pak0.pk3"},			Q3CFG,	{"baseq3",						"*fteq3"},	"Quake III Arena",					UPDATEURL(Q3),		"fteplug_quake3"},
	{"-quake3demo",	"q3demo",	"Quake3Demo",			{"demoq3/pak0.pk3"},			Q3CFG,	{"demoq3",						"*fteq3"},	"Quake III Arena Demo",				NULL,				"fteplug_quake3"},
	//the rest are not supported in any real way. maps-only mostly, if that
//	{"-quake4",		"q4",		"FTE-Quake4",			{"q4base/pak00.pk4"},			NULL,	{"q4base",						"*fteq4"},	"Quake 4"},
//	{"-et",			NULL,		"FTE-EnemyTerritory",	{"etmain/pak0.pk3"},			NULL,	{"etmain",						"*fteet"},	"Wolfenstein - Enemy Territory"},

//	{"-jk2",		"jk2",		"FTE-JK2",				{"base/assets0.pk3"},			NULL,	{"base",						"*ftejk2"},	"Jedi Knight II: Jedi Outcast"},
//	{"-warsow",		"warsow",	"FTE-Warsow",			{"basewsw/pak0.pk3"},			NULL,	{"basewsw",						"*ftewsw"},	"Warsow"},

	{"-cod4",		NULL,		"FTE-CoD4",				{"cod4.ico"},					NULL,	{"main",						"*ftecod"},	"Call of Duty 4",				NULL,				"fteplug_cod"},
	{"-cod2",		NULL,		"FTE-CoD2",				{"main/iw_00.iwd"},				NULL,	{"main",						"*ftecod"},	"Call of Duty 2",				NULL,				"fteplug_cod"},
	{"-cod",		NULL,		"FTE-CoD",				{"Main/pak0.pk3"},				NULL,	{"Main",						"*ftecod"},	"Call of Duty",					NULL,				"fteplug_cod"},
#endif
#if !defined(QUAKETC) && !defined(MINIMAL)
//	{"-doom",		"doom",		"FTE-Doom",				{"doom.wad"},					NULL,	{"*",							"*ftedoom"},"Doom"},
//	{"-doom2",		"doom2",	"FTE-Doom2",			{"doom2.wad"},					NULL,	{"*",							"*ftedoom"},"Doom2"},
//	{"-doom3",		"doom3",	"FTE-Doom3",			{"doom3.wad"},					NULL,	{"based3",						"*ftedoom3"},"Doom3"},

	//for the luls
//	{"-diablo2",	NULL,		"FTE-Diablo2",			{"d2music.mpq"},				NULL,	{"*",							"*fted2"},	"Diablo 2"},
#endif
	/* maintained by frag-net.com ~eukara */
	{"-halflife",	"halflife",	"Rad-Therapy",	{"valve/liblist.gam"},	HLCFG,	{"valve"},	"Rad-Therapy",	"https://www.frag-net.com/pkgs/halflife.txt", "valve-patch-radtherapy;fteplug_ffmpeg"},
	{"-gunman",	"gunman",	"Rad-Therapy",		{"rewolf/liblist.gam"},	HLCFG,	{"rewolf"},	"Gunman Chronicles",	"https://www.gunmanchronicles.com/packages.txt", "rewolf-patch-gunman;fteplug_ffmpeg"},
	{"-halflife2",	"halflife2",	"Rad-Therapy-II",	{"hl2/gameinfo.txt"},	HL2CFG,	{"hl2", "hl2mp"},	"Rad-Therapy II",						"https://www.frag-net.com/pkgs/halflife2.txt", "hl2-patch-radtherapy2;fteplug_ffmpeg;fteplug_ode;fteplug_hl2"},
	{"-gmod9",	"halflife2",	"Rad-Therapy-II",	{"gmod9/gameinfo.txt"},	HL2CFG,	{"css", "hl2", "hl2mp", "gmod9"},	"Free Will",		"https://www.frag-net.com/pkgs/halflife2.txt", "hl2mp-mod-gmod9;fteplug_ffmpeg;fteplug_ode;fteplug_hl2"},
#endif

	{NULL}
};




void FS_BeginManifestUpdates(void);
static void QDECL fs_game_callback(cvar_t *var, char *oldvalue);
static void COM_InitHomedir(ftemanifest_t *man);
hashtable_t filesystemhash;
static qboolean com_fschanged = true, com_fsneedreload;
qboolean com_installer = false;
qboolean fs_readonly;
static searchpath_t *fs_allowfileuri;
int waitingformanifest;
static unsigned int fs_restarts;
static quint64_t fs_origin_counter;
#define FS_TAS_POLICY_ROOTS 64
static struct { char name[MAX_OSPATH]; unsigned int kind; } fs_tas_roots[FS_TAS_POLICY_ROOTS];
static unsigned int fs_tas_rootcount;
static qboolean fs_tas_policy_init, fs_tas_policy_enabled, fs_tas_policy_began;
static char fs_tas_worldfile[MAX_OSPATH];
static const char *fs_tas_policy_error;
static char fs_tas_policy_detail[MAX_OSPATH];
static void *fs_tas_policy_mutex;
#ifdef __linux__
#define FS_TAS_DIRECTORY_HANDLES 256
#define FS_TAS_INPUT_FILES 4096
static struct {
	searchpathfuncs_t *handle;
	char physical[MAX_OSPATH];
	unsigned int kind;
} fs_tas_directories[FS_TAS_DIRECTORY_HANDLES];
typedef struct {
	char physical[MAX_OSPATH];
	quint64_t device, inode, links, size;
	qint64_t mtime, ctime;
	unsigned int mtime_ns, ctime_ns, kind;
} fs_tas_input_t;
static fs_tas_input_t fs_tas_inputs[FS_TAS_INPUT_FILES];
static unsigned int fs_tas_inputcount;
#endif
static unsigned int fs_listgen = 1;	//FTESurf Patch 846: see FS_ListGeneration
void *fs_thread_mutex;
float fs_accessed_time;	//timestamp of read (does not include flocates, which should normally happen via a cache).

//nettest (P26 Part 2): when non-empty, FS_FLocateFile PREFERS a searchpath whose logicalpath contains this
//string (the resolved absolute game dir).  Set briefly around the worldmodel BSP load (SV_SpawnServer) so a
//SPECIFIC game's copy of a same-named map loads (CS:S cs_assault over the higher-priority CS1.6 one) without
//reordering/rebuilding the searchpaths.  Empty => today's plain highest-priority behaviour.
char fs_preferhint[MAX_OSPATH];
// Portal and Portal 2 ship a different model AND collision hull under
// the same name. When both are required, honour mapdeps order within
// that pair, even when a user's persistent mounts are in reverse order.
static char fs_boxfirst[MAX_OSPATH], fs_boxsecond[MAX_OSPATH];
static qboolean FS_Cache_IsOurDir(const char *syspath);
static qboolean FS_Addon_IsFamily(const searchpath_t *sp, const char *syspath, size_t len);
static char fs_knife_assets_path[MAX_OSPATH];
static char fs_css_weapon_assets_path[MAX_OSPATH];
static char fs_portal_pack[2][MAX_OSPATH];
static double fs_portal_retry[2];
static cvar_t fs_portal_mounts = CVARFD("fs_portal_mounts", "0", CVAR_NOSET|CVAR_NOSAVE|CVAR_NOTFROMSERVER, "Bitmask of locally mounted Portal weapon assets (Portal = 1, Portal 2 = 2).");
#ifndef SERVERONLY
static cvar_t fs_legacy_viewmodels = CVARFD("fs_legacy_viewmodels", "0", CVAR_NOSET|CVAR_NOSAVE|CVAR_NOTFROMSERVER, "Installed CS:GO Legacy viewmodel aliases ready (local session only).");
static cvar_t fs_css_weapon_assets = CVARFD("fs_css_weapon_assets", "0", CVAR_NOSET|CVAR_NOSAVE|CVAR_NOTFROMSERVER, "Installed Counter-Strike: Source viewmodel mount: 0 not requested, 1 mounted, -1 unavailable. Session only.");
static cvar_t fs_rocket_assets = CVARFD("fs_rocket_assets", "0", CVAR_NOSET|CVAR_NOSAVE|CVAR_NOTFROMSERVER, "Rocket launcher assets from installed Steam games, this session: 0 not requested, -1 none found, else bits 1 Quake, 2 Quake remaster, 4 Team Fortress 2.");
static double fs_rocket_assets_retry[2];
static const char fs_knife_texture_alias[] = "materials/ftesurf/knife_legacy_t.vtf";
static cvar_t fs_knife_texture = CVARFD("fs_knife_texture", "0", CVAR_NOSET|CVAR_NOSAVE|CVAR_NOTFROMSERVER, "Engine-maintained readiness of the private installed Legacy Original-knife texture. No caller path or downloaded asset.");
#endif

static cvar_t fs_hidesyspaths		= CVARFD	("fs_hidesyspaths", IFWEB("0","1"), 0, "0: Show system paths in console prints that might appear in screenshots or video capture.\n1: Replace the start of filenames in console prints with generic prefixes that cannot leak private info like your operating system's user name.");
static cvar_t com_fs_cache			= CVARFD	("fs_cache", IFMINIMAL("2","1"), CVAR_ARCHIVE, "0: Do individual lookups.\n1: Scan all files for accelerated lookups. This provides a performance boost on windows and avoids case sensitivity issues on linux.\n2: like 1, but don't bother checking for external changes (avoiding the cost of rebuild the cache).");
//nettest (P25/P26): DEFAULT 1 (lazy) — at boot index every fs_addons.txt game's maps OFFLINE (no mount)
// and mount a game ON-DEMAND (fs_useaddons) only when one of its maps is selected. The on-demand mount is
// purely ADD-ONLY (FS_Addon_Mount appends a searchpath, never frees/rebuilds), so it is crash-safe while a
// map/backdrop server is loaded — unlike the old rebuild path (P26 KNOWN-BROKEN) which dangled loaded
// content. Games accumulate for the session (never unmounted mid-session). Boot hashes only the small base
// (valve+cstrike via the backdrop dep-mount); the heavy hl2/CSS .vpk + CoD .iwd stay lazy until selected.
// 0 = eager boot-time mounting of all games (old behaviour, escape hatch).
static cvar_t fs_lazyaddons			= CVARFD	("fs_lazyaddons", "1", CVAR_ARCHIVE, "Load extra games only when a map from them is picked, for faster startup. 1 on, 0 load all games at start.");
//ftesurf (P175): the SAME add-only mount, keyed on the map's own material list rather than on
//which game the map came from. fs_lazyaddons answers "this map belongs to CoD, mount CoD";
//this answers "this map is a Momentum map that references six TF2 concrete textures, mount TF2",
//which is a question no map index can answer and only the BSP can. See FS_AutoMountForMap.
static cvar_t fs_automount			= CVARFD	("fs_automount", "1", CVAR_ARCHIVE, "Automatically load a map's extra content pack when the map loads. 1 on, 0 off (such maps may look untextured).");
//ftesurf (P186): the third and last lever on map load time.  fs_automount mounts a map's Steam
//pack, fs_autounmount gives it back -- but a REPEAT visit still pays the mount again, and that
//mount is ~1.4s of directory walk and 14MB of allocation for TF2 whether the map reads six files
//out of it or six thousand.  This copies the files the map actually opened into <gamedir>/cache
//and, once it can prove the copy is complete, skips the mount entirely.
//
//NOT named fs_cache: that name is already taken by com_fs_cache, the filesystem NAME HASH.
//
//ftesurf (P197): the three faults P186 listed here are closed.
//  * The ordering inversion is gone because there is no global cache searchpath any more.
//    Files are namespaced per pack (<gamedir>/cache/<packkey>/...) and that directory is
//    mounted only on a proven load, from FS_AutoMountForMap, in the exact slot the pack it
//    replaces would have occupied.  Nothing above or below it moves, so it cannot shadow the
//    fs_addons.txt games -- not by a rule, but because there is nowhere else for it to go.
//  * The flat-directory collision (TF2's and CS:GO's copies of one filename landing on the
//    same path) is gone with the namespacing.
//  * The exit crash was never this feature's: see Patch 196.  FS_AddPathHandle wrote into the
//    filesystem name hash without checking com_fschanged, i.e. while that table still held
//    buckets belonging to a freed pack.  A populated <gamedir>/downloads reproduces it with
//    fs_assetcache 0.
//
//Completeness is now a NAME SET comparison -- visit 1 records what it harvested in the
//manifest, visit 2 is proven when its own set is a subset -- rather than P186's "nothing
//reached the pack", which only worked because the cache outranked the pack.
//
//STILL DEFAULT 0.  It is a disk-writing cache keyed on observed behaviour; it should be
//switched on deliberately, and `fs_cache_clear <map>` is the repair if one ever looks short.
static cvar_t fs_assetcache			= CVARFD	("fs_assetcache", "0", CVAR_ARCHIVE, "Keep a quick local copy of content from mounted game packs to speed up later visits. 0 off, 1 on.");
static cvar_t fs_autounmount		= CVARFD	("fs_autounmount", "1", CVAR_ARCHIVE, "Unload content packs again when a later map no longer needs them. 1 on, 0 keep them until you quit.");
/* ftesurf (P231): what fs_automount actually did for the map now loading, published so that
the material census in the hl2 plugin can stop guessing.

mod_vbsp.c's "N material(s) did not resolve" printed the same two hardcoded `fs_load` lines
for every miss on every map.  That advice is wrong far more often than it is right:
tools/mapdeps.py --audit puts 593 of the library's 1411 maps in the "references content NO
pack supplies" bucket, and surf_demise -- which has no dep line at all, precisely BECAUSE
the census established no pack resolves it -- was still being told to mount CS:GO.  The
engine knew better at that moment and simply had no way to say so.

  0  mapdeps.txt was read and names no pack for this map       -> no indexed dependency
  1  the pack(s) it names are mounted from disk
  2  the pack(s) it names are served from <gamedir>/cache      -> the ONE state where a short
                                                                  cache is worth suspecting
  3  it names a pack that did not resolve (game not installed) -> the ONLY state in which
                                                                  `fs_load` is right
  4  unknown: fs_automount is off, or there is no mapdeps.txt  -> claim nothing specific

The Source material pass can promote 0 or 4 to 1 when it finds an installed provider.
Published on EVERY path out of FS_AutoMountForMap, early returns included.  State 4 is the
initial value for exactly that reason: leave it unset on a path and the previous map's answer
is what the next map's warning quotes, which is the failure this cvar exists to end. */
static cvar_t fs_automount_state	= CVARFD	("fs_automount_state", "4", CVAR_NOSAVE, "Set by the game; leave it alone. Remembers what content pack the current map needed.");
static cvar_t fs_hl2_fallback = CVARFD("fs_hl2_fallback", "1", CVAR_ARCHIVE|CVAR_NOTFROMSERVER, "Use textures and sounds from installed Steam games when HL2 content is missing. Client only. 1 on, 0 off. Needs fs_restart.");
static cvar_t fs_hl2_provider = CVARFD("fs_hl2_provider", "", CVAR_NOSAVE|CVAR_NOSET|CVAR_NOTFROMSERVER, "Selected HL2 visual fallback, or empty when not used. Does not supply models or weapons.");
//FTESurf Patch 1382: the fs_addons.txt games FS_RemountAddons could not mount, so the material
//census stops saying "never shipped" when the game the map was checked against is just not found.
static cvar_t fs_addons_missing		= CVARFD	("fs_addons_missing", "", CVAR_NOSAVE, "Set by the game; leave it alone. Lists Steam games from your add-on list that could not be found.");
static cvar_t fs_steamlibs_note		= CVARFD	("fs_steamlibs_note", "", CVAR_NOSAVE|CVAR_NOSET, "Set by the game; leave it alone. Remembers the first Steam folder problem found.");
static char fs_steamlibs_seen[4096] = "\n";	//P1636: "<kind>:<key>\n" per steam_libraries.txt root/game already checked
static void FS_SteamLibs_Reset(void)
{	//fs_restart and a successful fs_steamlibs remove look again
	strcpy(fs_steamlibs_seen, "\n");
	Cvar_ForceSet(&fs_steamlibs_note, "");
}
static cvar_t fs_automount_spec		= CVARFD	("fs_automount_spec", "", CVAR_NOSAVE, "Set by the game; leave it alone. Remembers which content pack the current map asks for.");
//nettest: Half-Life ships its high-definition model pack as a SEPARATE gamedir sibling
//("valve" -> "valve_hd", "bshift" -> "bshift_hd", "anticlimax" -> "anticlimax_hd", ...),
//containing nothing but models/, sprites/ and sound/ overrides for the base game.
//
//Mounting it is not enough on its own.  Every fs_addons.txt game is added at the TAIL
//(FS_Addon_Mount's SPF_ADDON), so an _hd line appended by `fs_load` lands BELOW the base
//game it is supposed to override and loses every lookup.  The order that makes it work is
//the one thing an addon list cannot express, so it is done here instead: when this is set,
//FS_RemountAddons mounts each line's _hd sibling immediately BEFORE the line itself, which
//puts HD above its own base and below every game listed earlier.
//
//Takes effect on a searchpath rebuild - set it and `fs_restart`.
static cvar_t fs_hdmodels			= CVARFD	("fs_hdmodels", "0", CVAR_ARCHIVE, "Use the Half-Life high-definition model packs when installed. 0 off, 1 on. Needs fs_restart.");
static cvar_t fs_noreexec			= CVARD		("fs_noreexec", "0", "Disables automatic re-execing configs on gamedir switches.\nThis means your cvar defaults etc may be from the wrong mod, and cfg_save will leave that stuff corrupted!");
static cvar_t cfg_reload_on_gamedir = CVAR		("cfg_reload_on_gamedir", "1");
//Patch 494: NOTFROMSERVER -- the callback re-issues `gamedir` at RESTRICT_LOCAL, so a
//server setting this cvar walked around Patch 485's gate on `gamedir` itself.
static cvar_t fs_game				= CVARAFCD	("fs_game"/*q3*/, "", "game"/*q2/qs*/, CVAR_NOSAVE|CVAR_NORESET|CVAR_NOTFROMSERVER, fs_game_callback, "Provided for Q2 compat. Contains the subdir of the current mod.");
static cvar_t fs_gamepath			= CVARAFD	("fs_gamepath"/*q3ish*/, "", "fs_gamedir"/*q2*/, CVAR_NOUNSAFEEXPAND|CVAR_NOSET|CVAR_NOSAVE, "Provided for Q2/Q3 compat. System path of the active gamedir.");
static cvar_t fs_basepath			= CVARAFD	("fs_basepath"/*q3*/,    "", "fs_basedir"/*q2*/, CVAR_NOUNSAFEEXPAND|CVAR_NOSET|CVAR_NOSAVE, "Provided for Q2/Q3 compat. System path of the base directory.");
static cvar_t fs_homepath			= CVARAFD	("fs_homepath"/*q3ish*/, "", "fs_homedir"/*q2ish*/, CVAR_NOUNSAFEEXPAND|CVAR_NOSET|CVAR_NOSAVE, "Provided for Q2/Q3 compat. System path of the base directory.");
static cvar_t dpcompat_ignoremodificationtimes = CVARAFD("fs_packageprioritisation", "1", "dpcompat_ignoremodificationtimes", CVAR_NOUNSAFEEXPAND|CVAR_NOSAVE, "Favours the package that is:\n0: Most recently modified\n1: Is alphabetically last (favour z over a, 9 over 0).");
//FTESurf Patch 1979: NOTFROMSERVER: both are saved and both pick where later downloads come from (cl_parse.c falls
//back to the client's own sv_dlURL), so a server or its csprogs must not change them.
cvar_t	fs_dlURL					= CVARAFD(/*ioq3*/"sv_dlURL", "", /*dp*/"sv_curl_defaulturl", CVAR_NOTFROMSERVER|CVAR_SERVERINFO|IFWEB(CVAR_NOSAVE,CVAR_ARCHIVE), "Provides clients with an external url from which they can obtain pk3s/packages from an external http server instead of having to download over udp.");
cvar_t  cl_download_mapsrc			= CVARFD("cl_download_mapsrc", "", CVAR_NOTFROMSERVER|CVAR_ARCHIVE, "Specifies an http location prefix for map downloads. EG: \"http://example.com/path/gamemaps/\"");
cvar_t	fs_mapmaterials				= CVARFD("fs_mapmaterials", "1", CVAR_NOTFROMSERVER, "Let a map's own packed materials override the same files from games. 1 on, 0 off. Applies on the next map load.");
int active_fs_cachetype;
static int fs_referencetype;
int fs_finds;
void COM_CheckRegistered (void);
void Mods_FlushModList(void);
static void FS_ReloadPackFilesFlags(unsigned int reloadflags);
static void FS_RemountAddons(unsigned int loadstuff);	//nettest (P8): fs_load on-demand addon games
static void FS_SessionMounts_Forget(void);				//ftesurf (P1862): the session-only viewmodel packs are about to close
static void FS_AutoMount_Forget(void);					//ftesurf (P184): drop the automount bookkeeping; the searchpaths it names are about to stop existing
static void FS_Cache_Note(const char *fname, searchpath_t *sp);	//ftesurf (P186): record a file the asset cache should copy. Called from FS_FLocateFile, so it is declared here and defined next to the rest of the cache, far below.
static void FS_Cache_Forget(void);						//ftesurf (P186): abandon an in-flight harvest; the searchpaths it was reading from are about to stop existing
void FS_IndexAddonMaps(void);							//nettest (P25): offline maps_index.txt for the lazy-mount menu
static qboolean Sys_SteamHasFile(char *steambasedir,size_t steambasedirsize, const char *steamdir, const char *fname);

static void QDECL fs_game_callback(cvar_t *var, char *oldvalue)
{
	static qboolean runaway = false;
	char buf[MAX_OSPATH];
	if (!strcmp(var->string, oldvalue))
		return;	//no change here.
	if (runaway)
		return;	//ignore that
	runaway = true;
	Cmd_ExecuteString(va("gamedir %s\n", COM_QuotedString(var->string, buf, sizeof(buf), false)), RESTRICT_LOCAL);
	runaway = false;
}

static struct
{
	void *module;
	const char *extension;
	searchpathfuncs_t *(QDECL *OpenNew)(vfsfile_t *file, searchpathfuncs_t *parent, const char *filename, const char *desc, const char *prefix);
	qboolean loadscan;
} searchpathformats[64];

int FS_RegisterFileSystemType(void *module, const char *extension, searchpathfuncs_t *(QDECL *OpenNew)(vfsfile_t *file, searchpathfuncs_t *parent, const char *filename, const char *desc, const char *prefix), qboolean loadscan)
{
	unsigned int i;
	for (i = 0; i < sizeof(searchpathformats)/sizeof(searchpathformats[0]); i++)
	{
		if (searchpathformats[i].extension && !strcmp(searchpathformats[i].extension, extension))
			break;	//extension match always replaces
		if (!searchpathformats[i].extension && !searchpathformats[i].OpenNew)
			break;
	}
	if (i == sizeof(searchpathformats)/sizeof(searchpathformats[0]))
		return 0;

	searchpathformats[i].module = module;
	searchpathformats[i].extension = extension;
	searchpathformats[i].OpenNew = OpenNew;
	searchpathformats[i].loadscan = loadscan;
	com_fschanged = true;
	com_fsneedreload = true;

	return i+1;
}

void FS_UnRegisterFileSystemType(int idx)
{
	if ((unsigned int)(idx-1) >= sizeof(searchpathformats)/sizeof(searchpathformats[0]))
		return;

	searchpathformats[idx-1].OpenNew = NULL;
	searchpathformats[idx-1].module = NULL;
	com_fschanged = true;
	com_fsneedreload = true;

	//FS_Restart will be needed
}
void FS_UnRegisterFileSystemModule(void *module)
{
	int i;
	qboolean found = false;
	if (!fs_thread_mutex || Sys_LockMutex(fs_thread_mutex))
	{
		for (i = 0; i < sizeof(searchpathformats)/sizeof(searchpathformats[0]); i++)
		{
			if (searchpathformats[i].module == module)
			{
				searchpathformats[i].extension = NULL;
				searchpathformats[i].OpenNew = NULL;
				searchpathformats[i].module = NULL;
				found = true;
			}
		}
		if (fs_thread_mutex)
		{
			Sys_UnlockMutex(fs_thread_mutex);
			if (found)
			{
				Cmd_ExecuteString("fs_restart", RESTRICT_LOCAL);
			}
		}
	}
}

char *VFS_GETS(vfsfile_t *vf, char *buffer, size_t buflen)
{
	char in;
	char *out = buffer;
	size_t len;
	if (buflen <= 1)
		return NULL;
	len = buflen-1;
	while (len > 0)
	{
		if (VFS_READ(vf, &in, 1) != 1)
		{
			if (len == buflen-1)
				return NULL;
			*out = '\0';
			return buffer;
		}
		if (in == '\n')
			break;
		*out++ = in;
		len--;
	}
	*out = '\0';

	//if there's a trailing \r, strip it.
	if (out > buffer)
		if (out[-1] == '\r')
			out[-1] = 0;

	return buffer;
}

void VARGS VFS_PRINTF(vfsfile_t *vf, const char *format, ...)
{
	va_list		argptr;
	char		string[2048];

	va_start (argptr, format);
	vsnprintf (string,sizeof(string)-1, format,argptr);
	va_end (argptr);

	VFS_PUTS(vf, string);
}



#if defined(_WIN32) && !defined(FTE_SDL) && !defined(WINRT) && !defined(_XBOX)
//windows has a special helper function to handle legacy URIs.
#else
qboolean Sys_ResolveFileURL(const char *inurl, int inlen, char *out, int outlen)
{
	const unsigned char *i = inurl, *inend = inurl+inlen;
	unsigned char *o = out, *outend = out+outlen;
	unsigned char hex;

	//make sure its a file url...
	if (inlen < 5 || strncmp(inurl, "file:", 5))
		return false;
	i += 5;

	if (i+1 < inend && i[0] == '/' && i[1] == '/')
	{	//has an authority field...
		i+=2;
		//except we don't support authorities other than ourself...
		if (i >= inend || *i != '/')
			return false;	//must be an absolute path...
#ifdef _WIN32
		i++;	//on windows, (full)absolute paths start with a drive name...
#endif
	}
	else if (i < inend && i[0] == '/')
		;	// file:/foo (no authority)
	else
		return false;

	//everything else must be percent-encoded
	while (i < inend)
	{
		if (!*i || o == outend)
			return false;	//don't allow nulls...
		else if (*i == '/' && i+1<inend && i[1] == '/')
			return false;	//two slashes is invalid (can be parent directory on some systems, or just buggy or weird)
		else if (*i == '\\')
			return false;	//don't allow backslashes. they're meant to be percent-encoded anyway.
		else if (*i == '%' && i+2<inend)
		{
			hex = 0;
			if (i[1] >= 'A' && i[1] <= 'F')
				hex += i[1]-'A'+10;
			else if (i[1] >= 'a' && i[1] <= 'f')
				hex += i[1]-'a'+10;
			else if (i[1] >= '0' && i[1] <= '9')
				hex += i[1]-'0';
			else
			{
				*o++ = *i++;
				continue;
			}
			hex <<= 4;
			if (i[2] >= 'A' && i[2] <= 'F')
				hex += i[2]-'A'+10;
			else if (i[2] >= 'a' && i[2] <= 'f')
				hex += i[2]-'a'+10;
			else if (i[2] >= '0' && i[2] <= '9')
				hex += i[2]-'0';
			else
			{
				*o++ = *i++;
				continue;
			}
			*o++ = hex;
			i += 3;
		}
		else
			*o++ = *i++;
	}

	if (o == outend)
		return false;
	*o = 0;

	return true;
}
#endif




char	gamedirfile[MAX_OSPATH];
static char	pubgamedirfile[MAX_OSPATH];	//like gamedirfile, but not set to the fte-only paths


static searchpath_t *gameonly_homedir;
static searchpath_t *gameonly_gamedir;

char	com_gamepath[MAX_OSPATH];	//c:\games\quake
char	com_homepath[MAX_OSPATH];	//c:\users\foo\my docs\fte\quake
qboolean	com_homepathenabled;
static qboolean	com_homepathusable;	//com_homepath is safe, even if not enabled.

//char	com_configdir[MAX_OSPATH];	//homedir/fte/configs

int fs_hash_dups;
int fs_hash_files;







static const char *FS_GetCleanPath(const char *pattern, qboolean silent, char *outbuf, int outlen);
static void FS_RegisterDefaultFileSystems(void);
static void	COM_CreatePath (char *path);
static ftemanifest_t *FS_ReadDefaultManifest(char *newbasedir, size_t newbasedirsize, qboolean fixedbasedir);

#define ENFORCEFOPENMODE(mode) {if (strcmp(mode, "r") && strcmp(mode, "w")/* && strcmp(mode, "rw")*/)Sys_Error("fs mode %s is not permitted here\n");}






//forget a manifest entirely.
void FS_Manifest_Free(ftemanifest_t *man)
{
	int i, j;
	if (!man)
		return;
	Z_Free(man->filename);
	Z_Free(man->updateurl);
	Z_Free(man->installation);
	Z_Free(man->formalname);
#ifdef PACKAGEMANAGER
	Z_Free(man->downloadsurl);
	Z_Free(man->installupd);
#endif
	Z_Free(man->mainconfig);
	Z_Free(man->schemes);
	Z_Free(man->protocolname);
	Z_Free(man->eula);
	Z_Free(man->defaultexec);
	Z_Free(man->defaultoverrides);
	Z_Free(man->basedir);
	Z_Free(man->iconname);
	for (i = 0; i < sizeof(man->gamepath) / sizeof(man->gamepath[0]); i++)
	{
		Z_Free(man->gamepath[i].path);
	}
	for (i = 0; i < sizeof(man->package) / sizeof(man->package[0]); i++)
	{
		Z_Free(man->package[i].packagename);
		Z_Free(man->package[i].path);
		Z_Free(man->package[i].prefix);
		Z_Free(man->package[i].condition);
		Z_Free(man->package[i].sha512);
		Z_Free(man->package[i].signature);
		for (j = 0; j < sizeof(man->package[i].mirrors) / sizeof(man->package[i].mirrors[0]); j++)
			Z_Free(man->package[i].mirrors[j]);
	}
	Z_Free(man);
}

//clone a manifest, so we can hack at it.
static ftemanifest_t *FS_Manifest_Clone(ftemanifest_t *oldm)
{
	ftemanifest_t *newm;
	int i, j;
	newm = Z_Malloc(sizeof(*newm));
	if (oldm->updateurl)
		newm->updateurl = Z_StrDup(oldm->updateurl);
	if (oldm->installation)
		newm->installation = Z_StrDup(oldm->installation);
	if (oldm->formalname)
		newm->formalname = Z_StrDup(oldm->formalname);
#ifdef PACKAGEMANAGER
	if (oldm->downloadsurl)
		newm->downloadsurl = Z_StrDup(oldm->downloadsurl);
	if (oldm->installupd)
		newm->installupd = Z_StrDup(oldm->installupd);
#endif
	if (oldm->schemes)
		newm->schemes = Z_StrDup(oldm->schemes);
	if (oldm->protocolname)
		newm->protocolname = Z_StrDup(oldm->protocolname);
	if (oldm->eula)
		newm->eula = Z_StrDup(oldm->eula);
	if (oldm->defaultexec)
		newm->defaultexec = Z_StrDup(oldm->defaultexec);
	if (oldm->defaultoverrides)
		newm->defaultoverrides = Z_StrDup(oldm->defaultoverrides);
	if (oldm->iconname)
		newm->iconname = Z_StrDup(oldm->iconname);
	if (oldm->basedir)
		newm->basedir = Z_StrDup(oldm->basedir);
	if (oldm->mainconfig)
		newm->mainconfig = Z_StrDup(oldm->mainconfig);
	newm->homedirtype = oldm->homedirtype;

	for (i = 0; i < sizeof(newm->gamepath) / sizeof(newm->gamepath[0]); i++)
	{
		if (oldm->gamepath[i].path)
			newm->gamepath[i].path = Z_StrDup(oldm->gamepath[i].path);
		newm->gamepath[i].flags = oldm->gamepath[i].flags;
	}
	for (i = 0; i < sizeof(newm->package) / sizeof(newm->package[0]); i++)
	{
		newm->package[i].type = oldm->package[i].type;
		newm->package[i].crc = oldm->package[i].crc;
		newm->package[i].crcknown = oldm->package[i].crcknown;
		if (oldm->package[i].packagename)
			newm->package[i].packagename = Z_StrDup(oldm->package[i].packagename);
		if (oldm->package[i].path)
			newm->package[i].path = Z_StrDup(oldm->package[i].path);
		if (oldm->package[i].prefix)
			newm->package[i].prefix = Z_StrDup(oldm->package[i].prefix);
		if (oldm->package[i].condition)
			newm->package[i].condition = Z_StrDup(oldm->package[i].condition);
		if (oldm->package[i].sha512)
			newm->package[i].sha512 = Z_StrDup(oldm->package[i].sha512);
		if (oldm->package[i].signature)
			newm->package[i].signature = Z_StrDup(oldm->package[i].signature);
		newm->package[i].filesize = oldm->package[i].filesize;
		for (j = 0; j < sizeof(newm->package[i].mirrors) / sizeof(newm->package[i].mirrors[0]); j++)
			if (oldm->package[i].mirrors[j])
				newm->package[i].mirrors[j] = Z_StrDup(oldm->package[i].mirrors[j]);
	}

	newm->security = oldm->security;

	return newm;
}

static void FS_Manifest_Print(ftemanifest_t *man)
{
	char buffer[65536];
	int i, j;
	if (man->updateurl)
		Con_Printf("updateurl %s\n", COM_QuotedString(man->updateurl, buffer, sizeof(buffer), false));
	if (man->eula)
		Con_Printf("eula %s\n", COM_QuotedString(man->eula, buffer, sizeof(buffer), false));
	if (man->installation)
		Con_Printf("game %s\n", COM_QuotedString(man->installation, buffer, sizeof(buffer), false));
	if (man->formalname)
		Con_Printf("name %s\n", COM_QuotedString(man->formalname, buffer, sizeof(buffer), false));
	if (man->mainconfig)
		Con_Printf("mainconfig %s\n", COM_QuotedString(man->mainconfig, buffer, sizeof(buffer), false));
#ifdef PACKAGEMANAGER
	if (man->downloadsurl)
		Con_Printf("downloadsurl %s\n", COM_QuotedString(man->downloadsurl, buffer, sizeof(buffer), false));
	if (man->installupd)
		Con_Printf("install %s\n", COM_QuotedString(man->installupd, buffer, sizeof(buffer), false));
#endif
	if (man->schemes)
		Con_Printf("schemes %s\n", COM_QuotedString(man->schemes, buffer, sizeof(buffer), false));
	if (man->protocolname)
		Con_Printf("protocolname %s\n", COM_QuotedString(man->protocolname, buffer, sizeof(buffer), false));
	if (man->defaultexec)
	{
		char *s = buffer, *e;
		for (s = man->defaultexec; *s; s = e)
		{
			e = strchr(s, '\n');
			if (e)
			{
				*e = 0;
				Con_Printf("-%s\n", s);
				*e++ = '\n';
			}
			else
			{
				Con_Printf("-%s\n", s);
				e = s+strlen(s);
			}
		}
		//Con_Printf("defaultexec %s\n", COM_QuotedString(man->defaultexec, buffer, sizeof(buffer), false));
	}
	if (man->defaultoverrides)
	{
		char *s = buffer, *e;
		for (s = man->defaultoverrides; *s; s = e)
		{
			e = strchr(s, '\n');
			if (e)
			{
				*e = 0;
				Con_Printf("+%s\n", s);
				*e++ = '\n';
			}
			else
			{
				Con_Printf("+%s\n", s);
				e = s+strlen(s);
			}
		}
		//Con_Printf("%s", man->defaultoverrides);
	}
	if (man->iconname)
		Con_Printf("icon %s\n", COM_QuotedString(man->iconname, buffer, sizeof(buffer), false));
	if (man->basedir)
		Con_Printf("basedir %s\n", COM_QuotedString(man->basedir, buffer, sizeof(buffer), false));

	for (i = 0; i < sizeof(man->gamepath) / sizeof(man->gamepath[0]); i++)
	{
		if (man->gamepath[i].path)
		{
			char *str = va("%s%s%s",
				(man->gamepath[i].flags & GAMEDIR_QSHACK)?"/":"",
				(man->gamepath[i].flags & GAMEDIR_PRIVATE)?"*":"",
				man->gamepath[i].path);

			if (man->gamepath[i].flags & GAMEDIR_BASEGAME)
				Con_Printf("basegame %s\n", COM_QuotedString(str, buffer, sizeof(buffer), false));
			else
				Con_Printf("gamedir %s\n", COM_QuotedString(str, buffer, sizeof(buffer), false));
		}
	}

	for (i = 0; i < sizeof(man->package) / sizeof(man->package[0]); i++)
	{
		if (man->package[i].path)
		{
			if (man->package[i].type == mdt_installation)
				Con_Printf("library ");
			else
				Con_Printf("package ");
			Con_Printf("%s", COM_QuotedString(man->package[i].path, buffer, sizeof(buffer), false));
			if (man->package[i].prefix)
				Con_Printf(" name %s", COM_QuotedString(man->package[i].packagename, buffer, sizeof(buffer), false));
			if (man->package[i].prefix)
				Con_Printf(" prefix %s", COM_QuotedString(man->package[i].prefix, buffer, sizeof(buffer), false));
			if (man->package[i].condition)
				Con_Printf(" condition %s", COM_QuotedString(man->package[i].condition, buffer, sizeof(buffer), false));
			if (man->package[i].filesize)
				Con_Printf(" filesize %"PRIuQOFS, man->package[i].filesize);
			if (man->package[i].sha512)
				Con_Printf(" sha512 %s", COM_QuotedString(man->package[i].sha512, buffer, sizeof(buffer), false));
			if (man->package[i].signature)
				Con_Printf(" signature %s", COM_QuotedString(man->package[i].signature, buffer, sizeof(buffer), false));
			if (man->package[i].crcknown)
				Con_Printf(" crc 0x%x", man->package[i].crc);
			for (j = 0; j < sizeof(man->package[i].mirrors) / sizeof(man->package[i].mirrors[0]); j++)
				if (man->package[i].mirrors[j])
					Con_Printf(" %s", COM_QuotedString(man->package[i].mirrors[j], buffer, sizeof(buffer), false));
			Con_Printf("\n");
		}
	}
}

//forget any mod dirs.
static void FS_Manifest_PurgeGamedirs(ftemanifest_t *man)
{
	int i;
	if (man->filename)
		Z_Free(man->filename);
	man->filename = NULL;

	for (i = 0; i < sizeof(man->gamepath) / sizeof(man->gamepath[0]); i++)
	{
		if (man->gamepath[i].path && !(man->gamepath[i].flags&GAMEDIR_BASEGAME))
		{
			Z_Free(man->gamepath[i].path);
			man->gamepath[i].path = NULL;

			//FIXME: remove packages from the removed paths.
		}
	}
}

//create a new empty manifest with default values.
static ftemanifest_t *FS_Manifest_Create(const char *syspath, const char *basedir)
{
	ftemanifest_t *man = Z_Malloc(sizeof(*man));

	if (syspath)
	{
		char base[MAX_QPATH];
		COM_FileBase(syspath, base, sizeof(base));
		if (*base && Q_strcasecmp(base, "default"))
			man->formalname = Z_StrDup(base);
	}

#ifdef _DEBUG	//FOR TEMPORARY TESTING ONLY.
//	man->doinstall = true;
#endif

	if (syspath)
		man->filename = Z_StrDup(syspath);	//this should be a system path.
	if (basedir)
		man->basedir = Z_StrDup(basedir);	//this should be a system path.

#ifdef QUAKETC
	man->mainconfig = Z_StrDup("config.cfg");
#else
	man->mainconfig = Z_StrDup("fte.cfg");
#endif
	return man;
}

static qboolean FS_Manifest_ParsePackage(ftemanifest_t *man, int packagetype)
{
	//CMD [deparch] packagename qhash [archivedfilename] [prefix skip/this/] [mirror url] [[filesize foo] [sha512 hash] [signature "base64"]]
	char *path = "";
	unsigned int crc = 0;
	qboolean crcknown = false;
	char *packagename = NULL;
	char *legacyextractname = NULL;
	char *condition = NULL;
	char *prefix = NULL;
	char *arch = NULL;
	char *signature = NULL;
	char *sha512 = NULL;
	qofs_t filesize = 0;
	unsigned int arg = 1;
	unsigned int mirrors = 0;
	char *mirror[countof(man->package[0].mirrors)];
	size_t i, j;
	char *a;

	a = Cmd_Argv(0);
	if (!Q_strcasecmp(a, "managedpackage"))
		;
	else
	{
		if (!Q_strcasecmp(a, "filedependancies") || !Q_strcasecmp(a, "archiveddependancies"))
			arch = Cmd_Argv(arg++);

		path = Cmd_Argv(arg++);

#ifdef HAVE_LEGACY
		a = Cmd_Argv(arg);
		if (!strcmp(a, "-"))
		{
			arg++;
		}
		else if (*a)
		{
			crc = strtoul(a, &a, 0);
			if (!*a)
			{
				crcknown = true;
				arg++;
			}
		}

		if (!strncmp(Cmd_Argv(0), "archived", 8))
			legacyextractname = Cmd_Argv(arg++);
#endif
	}

	while (arg < Cmd_Argc())
	{
		a = Cmd_Argv(arg++);
		if (!strcmp(a, "crc"))
		{
			crcknown = true;
			crc = strtoul(Cmd_Argv(arg++), NULL, 0);
		}
		else if (!strcmp(a, "condition"))
			condition = Cmd_Argv(arg++);
		else if (!strcmp(a, "prefix"))
			prefix = Cmd_Argv(arg++);
		else if (!strcmp(a, "arch"))
			arch = Cmd_Argv(arg++);
		else if (!strcmp(a, "signature"))
			signature = Cmd_Argv(arg++);
		else if (!strcmp(a, "sha512"))
			sha512 = Cmd_Argv(arg++);
		else if (!strcmp(a, "name"))
			packagename = Cmd_Argv(arg++);
		else if (!strcmp(a, "filesize")||!strcmp(a, "size"))
			filesize = strtoull(Cmd_Argv(arg++), NULL, 0);
		else if (!strcmp(a, "mirror"))
		{
			a = Cmd_Argv(arg++);
			goto mirror;	//oo evil.
		}
		else if (strchr(a, ':') || man->parsever < 1)
		{
mirror:
			if (mirrors == countof(mirror))
				Con_Printf(CON_WARNING"too many mirrors for package %s\n", path);
			else if (legacyextractname)
			{
				if (!strcmp(legacyextractname, "xz") || !strcmp(legacyextractname, "gz"))
					mirror[mirrors++] = Z_StrDupf("%s:%s", legacyextractname, a);
				else
					mirror[mirrors++] = Z_StrDupf("unzip:%s,%s", legacyextractname, a);
			}
			else
				mirror[mirrors++] = Z_StrDup(a);
		}
		else if (man->parsever <= MANIFEST_CURRENTVER)
			Con_Printf(CON_WARNING"unknown mirror / property %s for package %s\n", a, path);
	}

	for (i = 0; i < countof(man->package); i++)
	{
		if (!man->package[i].path)
		{
			if (packagetype == mdt_singlepackage && (!strchr(path, '/') || strchr(path, ':') || strchr(path, '\\')))
			{
				Con_Printf(CON_WARNING"invalid package path specified in manifest (%s)\n", path);
				break;
			}
			if (arch)
			{
#ifdef PLATFORM
				if (Q_strcasecmp(PLATFORM, arch)
					&& Q_strcasecmp(PLATFORM"_"ARCH_CPU_POSTFIX, arch)
#ifdef ARCH_ALTCPU_POSTFIX
					&& Q_strcasecmp(PLATFORM"_"ARCH_ALTCPU_POSTFIX, arch)
#endif
					)
#endif
				{
					Con_Printf(CON_WARNING"package archetecture does not match %s\n", PLATFORM"_"ARCH_CPU_POSTFIX);
					break;
				}
			}
			man->package[i].packagename = packagename?Z_StrDup(packagename):NULL;
			man->package[i].type = packagetype;
			man->package[i].path = Z_StrDup(path);
			man->package[i].prefix = prefix?Z_StrDup(prefix):NULL;
			man->package[i].condition = condition?Z_StrDup(condition):NULL;
			man->package[i].sha512 = sha512?Z_StrDup(sha512):NULL;
			man->package[i].signature = signature?Z_StrDup(signature):NULL;
			man->package[i].filesize = filesize;
			man->package[i].crcknown = crcknown;
			man->package[i].crc = crc;
			for (j = 0; j < mirrors; j++)
				man->package[i].mirrors[j] = mirror[j];
			return true;
		}
	}
	if (i == countof(man->package))
		Con_Printf(CON_WARNING"Too many packages specified in manifest\n");
	for (j = 0; j < mirrors; j++)
		Z_Free(mirror[j]);
	return false;
}

//FTESurf P1593: `ftesurf` and `worldofsurf` are one game. The first is the wire spelling (what servers
//announce, demos record and download URLs name); the local folder may be either.
static const char *fs_gamedir_aliases[] = {"ftesurf", "worldofsurf"};

//case-insensitive and blind to the trailing dots and spaces Windows drops from a folder name.
static qboolean FS_GamedirNameIs(const char *dir, const char *name)
{
	size_t len = strlen(dir), n = strlen(name);
	while (len && (dir[len-1] == '.' || dir[len-1] == ' '))
		len--;
	return len == n && !Q_strncasecmp(dir, name, n);
}
static qboolean FS_GamedirIsIdentity(const char *dir)
{
	size_t j;
	for (j = 0; dir && j < countof(fs_gamedir_aliases); j++)
		if (FS_GamedirNameIs(dir, fs_gamedir_aliases[j]))
			return true;
	return false;
}
//man's basegame in its own spelling when it is either identity name, else NULL. Lives in man.
static const char *FS_Manifest_IdentityBase(ftemanifest_t *man)
{
	size_t i;
	for (i = 0; man && i < countof(man->gamepath); i++)
		if (man->gamepath[i].path && (man->gamepath[i].flags & GAMEDIR_BASEGAME) &&
			FS_GamedirIsIdentity(man->gamepath[i].path))
			return man->gamepath[i].path;
	return NULL;
}

static qboolean FS_GamedirIsOkay(const char *path, qboolean verbose)
{
	char tmp[MAX_QPATH];
	if (!*path || strchr(path, '\n') || strchr(path, '\r') || !strcmp(path, ".") || !strcmp(path, "..") || strchr(path, ':') || strchr(path, '/') || strchr(path, '\\') || strchr(path, '$'))
	{
		if (verbose)
			Con_Printf(CON_WARNING"Illegal path specified: %s\n", path);
		return false;
	}

	//don't allow leading dots, hidden files are evil.
	//don't allow complex paths. those are evil too.
	if (!*path || *path == '.' || !strcmp(path, ".") || strstr(path, "..") || strstr(path, "/")
		|| strstr(path, "\\") || strstr(path, ":") || strstr(path, "\""))
	{
		if (verbose)
			Con_Printf ("Gamedir should be a single filename, not \"%s\"\n", path);
		return false;
	}

	//some gamedirs should never be used for actual games/mods. Reject them.
	if (!Q_strncasecmp(path, "downloads", 9) ||	//QI stuff uses this for arbitrary downloads. it doesn't make sense as a gamedir.
		!Q_strncasecmp(path, "docs", 4) ||		//don't pollute this
		!Q_strncasecmp(path, "help", 4) ||		//don't pollute this
		!Q_strncasecmp(path, "bin", 3) ||		//if scripts try executing stuff here then we want to make extra sure that we don't allow writing anything within it.
		!Q_strncasecmp(path, "lib", 3) ||		//same deal
		!Q_strncasecmp(path, "dlss", 4) ||		//FTESurf: the player's own library files (vk_dlss)
		!Q_strncasecmp(path, "httpq", 5))		//FTESurf Patch 1704: run evidence waiting for upload (cl_receipt.c); never a gamedir or package
	{
		if (verbose)
			Con_Printf ("Gamedir should not be \"%s\"\n", path);
		return false;
	}

	//this checks for system-specific entries.
	if (!FS_GetCleanPath(path, true, tmp, sizeof(tmp)))
	{
		if (verbose)
			Con_Printf ("Gamedir should not be \"%s\"\n", path);
		return false;
	}

	return true;
}

//parse Cmd_Argv tokens into the manifest.
static qboolean FS_Manifest_ParseTokens(ftemanifest_t *man)
{
	qboolean result = true;
	char *cmd = Cmd_Argv(0);
	if (!*cmd)
		return result;

	if (*cmd == '*')
		cmd++;

	if (!Q_strcasecmp(cmd, "ftemanifestver") || !Q_strcasecmp(cmd, "ftemanifest"))
		man->parsever = atoi(Cmd_Argv(1));
	else if (!Q_strcasecmp(cmd, "minver"))
	{
		//ignore minimum versions for other engines.
		if (!strcmp(Cmd_Argv(2), DISTRIBUTION))
			man->minver = atoi(Cmd_Argv(3));
	}
	else if (!Q_strcasecmp(cmd, "maxver"))
	{
		//ignore minimum versions for other engines.
		if (!strcmp(Cmd_Argv(2), DISTRIBUTION))
			man->maxver = atoi(Cmd_Argv(3));
	}
	else if (!Q_strcasecmp(cmd, "game"))
	{
		Z_Free(man->installation);
		man->installation = Z_StrDup(Cmd_Argv(1));
	}
	else if (!Q_strcasecmp(cmd, "name"))
	{
		Z_Free(man->formalname);
		man->formalname = Z_StrDup(Cmd_Argv(1));
	}
	else if (!Q_strcasecmp(cmd, "eula"))
	{
		Z_Free(man->eula);
		man->eula = Z_StrDup(Cmd_Argv(1));
	}
#ifdef PACKAGEMANAGER
	else if (!Q_strcasecmp(cmd, "downloadsurl"))
	{
		if (man->downloadsurl)
			Z_StrCat(&man->downloadsurl, " ");
		Z_StrCat(&man->downloadsurl, Cmd_Argv(1));
	}
	else if (!Q_strcasecmp(cmd, "install"))
	{
		if (man->installupd)
			Z_StrCat(&man->installupd, va(";%s", Cmd_Argv(1)));
		else
			man->installupd = Z_StrDup(Cmd_Argv(1));
	}
#endif
	else if (!Q_strcasecmp(cmd, "schemes"))
	{
		int i;
		Z_Free(man->schemes);
		man->schemes = Z_StrDup(Cmd_Argv(1));
		for (i = 2; i < Cmd_Argc(); i++)
			Z_StrCat(&man->schemes, va(" %s", Cmd_Argv(i)));
	}
	else if (!Q_strcasecmp(cmd, "protocolname"))
	{
		Z_Free(man->protocolname);
		man->protocolname = Z_StrDup(Cmd_Argv(1));
	}
	else if (!Q_strcasecmp(cmd, "mainconfig"))
	{
		Z_Free(man->mainconfig);
		if (strcmp(".cfg", COM_GetFileExtension(Cmd_Argv(1),NULL)))
			man->mainconfig = Z_StrDupf("%s.cfg", Cmd_Argv(1));
		else
			man->mainconfig = Z_StrDup(Cmd_Argv(1));
	}
	else if (!Q_strcasecmp(cmd, "defaultexec"))
	{
		Z_Free(man->defaultexec);
		man->defaultexec = Z_StrDup(Cmd_Argv(1));
	}
	else if (!Q_strcasecmp(cmd, "-bind") || !Q_strcasecmp(cmd, "-set") || !Q_strcasecmp(cmd, "-seta") || !Q_strcasecmp(cmd, "-alias") || !Q_strncasecmp(cmd, "-", 1))
	{
		Z_StrCat(&man->defaultexec, va("%s %s\n", Cmd_Argv(0)+1, Cmd_Args()));
	}
	else if (!Q_strcasecmp(cmd, "bind") || !Q_strcasecmp(cmd, "set") || !Q_strcasecmp(cmd, "seta") || !Q_strcasecmp(cmd, "alias") || !Q_strncasecmp(cmd, "+", 1))
	{
		Z_StrCat(&man->defaultoverrides, va("%s %s\n", Cmd_Argv(0), Cmd_Args()));
	}
#ifdef HAVE_LEGACY
	else if (!Q_strcasecmp(cmd, "rtcbroker"))
	{
		Z_StrCat(&man->defaultexec, va("set %s %s\n", net_ice_broker.name, Cmd_Args()));
	}
#endif
	else if (!Q_strcasecmp(cmd, "updateurl"))
	{
		Z_Free(man->updateurl);
		man->updateurl = Z_StrDup(Cmd_Argv(1));
	}
	else if (!Q_strcasecmp(cmd, "icon"))	//relative path to an icon image (typically png)
	{
		Z_Free(man->iconname);
		man->iconname = Z_StrDup(Cmd_Argv(1));
	}
	else if (!Q_strcasecmp(cmd, "disablehomedir") || !Q_strcasecmp(cmd, "homedirmode"))
	{
		char *arg = Cmd_Argv(1);
		if (!Q_strcasecmp(arg, "auto"))
			man->homedirtype = MANIFEST_HOMEDIRWHENREADONLY;
		else if (!*arg || atoi(arg) || !Q_strcasecmp(arg, "never"))
			man->homedirtype = MANIFEST_NOHOMEDIR;
		else if (!atoi(arg) || !Q_strcasecmp(arg, "force") || !Q_strcasecmp(arg, "always"))
			man->homedirtype = MANIFEST_FORCEHOMEDIR;
	}
	else if (!Q_strcasecmp(cmd, "basegame") || !Q_strcasecmp(cmd, "gamedir"))
	{
		int i;
		char *newdir = Cmd_Argv(1);
		qboolean basegame = !Q_strcasecmp(cmd, "basegame");

		//FTESurf P1593: per name, as FS_Manifest_ChangeGameDir splits a server's list: neither identity,
		//in any spelling, is ever a mod over an identity base.
		if (!basegame && FS_GamedirIsIdentity(newdir) && FS_Manifest_IdentityBase(man))
			return true;

		for (i = 0; i < sizeof(man->gamepath) / sizeof(man->gamepath[0]); i++)
		{
			if (man->gamepath[i].path)
			{
				if (!Q_strcasecmp(man->gamepath[i].path, newdir))
				{
					if (basegame && !(man->gamepath[i].flags & GAMEDIR_BASEGAME))
					{
						Z_Free(man->gamepath[i].path);
						man->gamepath[i].path = NULL;	//if we're adding a basegame when there's a mod game with the same name then drop the redundant mod name
						man->gamepath[i].flags = 0;
					}
					else
						return true;	//already in there, don't add a conflicting one.
				}
			}
		}

		for (i = 0; i < sizeof(man->gamepath) / sizeof(man->gamepath[0]); i++)
		{
			if (!man->gamepath[i].path)
			{
				man->gamepath[i].flags = GAMEDIR_DEFAULTFLAGS;
				if (!Q_strcasecmp(cmd, "basegame"))
					man->gamepath[i].flags |= GAMEDIR_BASEGAME;

				if (*newdir == '/')
				{
					newdir++;
					man->gamepath[i].flags |= GAMEDIR_QSHACK;
				}
				if (*newdir == '*')
				{	//*dir makes the dir 'private' and not networked.
					newdir++;
					man->gamepath[i].flags |= GAMEDIR_PRIVATE;
					if (!*newdir)
					{	//a single asterisk means load packages from the basedir (but not other files). This is for doom compat.
						man->gamepath[i].flags |= GAMEDIR_USEBASEDIR;
						man->gamepath[i].flags |= GAMEDIR_READONLY;	//must also be readonly, just in case.
						man->gamepath[i].path = Z_StrDup(newdir);
						break;
					}
				}
				if (!strncmp(newdir, "steam:", 6))
				{	//"steam:Subdir/gamedir"
					char *sl = strchr(newdir+6, '/');
					if (!sl)
						break;	//malformed steam link
					man->gamepath[i].flags |= GAMEDIR_PRIVATE|GAMEDIR_STEAMGAME;
					*sl = 0;
					if (!FS_GamedirIsOkay(sl+1, true))
						break;
					*sl = '/';
					man->gamepath[i].path = Z_StrDup(newdir);
					break;
				}

				if (!FS_GamedirIsOkay(newdir, true))
					break;
				man->gamepath[i].path = Z_StrDup(newdir);
				break;
			}
		}
		if (i == sizeof(man->gamepath) / sizeof(man->gamepath[0]))
		{
			Con_Printf("Too many game paths specified in manifest\n");
		}
	}
	//FIXME: these should generate package-manager entries.
#ifdef HAVE_LEGACY
	else if (!Q_strcasecmp(cmd, "filedependancies") || !Q_strcasecmp(cmd, "archiveddependancies"))
		FS_Manifest_ParsePackage(man, mdt_installation);
	else if (!Q_strcasecmp(cmd, "archivedpackage"))
		FS_Manifest_ParsePackage(man, mdt_singlepackage);
#endif
	else if (!Q_strcasecmp(cmd, "library"))
		FS_Manifest_ParsePackage(man, mdt_installation);
	else if (!Q_strcasecmp(cmd, "package") || !Q_strcasecmp(cmd, "archivedpackage"))
		FS_Manifest_ParsePackage(man, mdt_singlepackage);
	else if (!Q_strcasecmp(cmd, "basedir"))
	{	//allow explicit basedirs when this is an actual file on the user's system, and we don't have an explicit one.
		//this should only happen from parsing /etc/xdg/games/*.fmf
		if (!man->basedir && man->filename)
			man->basedir = Z_StrDup(Cmd_Argv(1));
	}
	else
	{
		Con_Printf("Unknown token: %s\n", cmd);
		result = false;
	}
	return result;
}
//if the manifest omits some expected stuff, give it some defaults to match known game names (so fmf files can defer to the engine instead of having to be maintained separately).
static void FS_Manifest_SetDefaultSettings(ftemanifest_t *man, const gamemode_info_t *game)
{
	int j;

	if (game)
	{
		//if there's no base dirs, edit the manifest to give it its default ones.
		for (j = 0; j < sizeof(man->gamepath) / sizeof(man->gamepath[0]); j++)
		{
			if (man->gamepath[j].path && (man->gamepath[j].flags&GAMEDIR_BASEGAME))
				break;
		}
		if (j == sizeof(man->gamepath) / sizeof(man->gamepath[0]))
		{
			for (j = 0; j < 4; j++)
				if (game->dir[j])
				{
					Cmd_TokenizeString(va("basegame \"%s\"", game->dir[j]), false, false);
					FS_Manifest_ParseTokens(man);
				}
		}

		if (!man->schemes)
		{
			Cmd_TokenizeString(va("schemes \"%s\"", game->argname+1), false, false);
			FS_Manifest_ParseTokens(man);
		}

#ifdef PACKAGEMANAGER
		if (!man->downloadsurl && game->downloadsurl)
		{
#ifndef FTE_TARGET_WEB
			if (*game->downloadsurl == '/')
			{
				conchar_t musite[256], *e;
				char site[256];
				char *oldprefix = "http://fte.";
				char *newprefix = "https://updates.";
				e = COM_ParseFunString(CON_WHITEMASK, ENGINEWEBSITE, musite, sizeof(musite), false);
				COM_DeFunString(musite, e, site, sizeof(site)-1, true, true);
				if (!strncmp(site, oldprefix, strlen(oldprefix)))
				{
					memmove(site+strlen(newprefix), site+strlen(oldprefix), strlen(site)-strlen(oldprefix)+1);
					memcpy(site, newprefix, strlen(newprefix));
				}
				man->downloadsurl = Z_StrDupf("%s%s", site, game->downloadsurl);
			}
			else
#endif
				man->downloadsurl = Z_StrDup(game->downloadsurl);
			FS_Manifest_ParseTokens(man);
		}
		if (!man->installupd && game->needpackages)
			man->installupd = Z_StrDup(game->needpackages);
#endif

		if (!man->protocolname)
			man->protocolname = Z_StrDup(game->protocolname);

		if (!man->defaultexec && game->customexec)
		{
			const char *e = game->customexec;
			while (e[0] == '/' && e[1] == '/')
			{
				e+=2;
				while(*e)
				{
					if (*e++ == '\n')
						break;
				}
			}
			man->defaultexec = Z_StrDup(e);
		}

		if (!man->formalname)
			man->formalname = Z_StrDup(game->poshname);
	}


	if (!man->formalname && man->installation && *man->installation)
		man->formalname = Z_StrDup(man->installation);
	else if (!man->formalname)
		man->formalname = Z_StrDup(FULLENGINENAME);
}
//read a manifest file
ftemanifest_t *FS_Manifest_ReadMem(const char *fname, const char *basedir, const char *data)
{
	int ver;
	int i;
	ftemanifest_t *man;
	if (!data)
		return NULL;
	while (*data == ' ' || *data == '\t' || *data == '\r' || *data == '\n')
		data++;
	if (!*data)
		return NULL;

	man = FS_Manifest_Create(fname, basedir);

	while (data && *data)
	{
		data = Cmd_TokenizeString(data, false, false);
		if (!FS_Manifest_ParseTokens(man) && man->parsever <= 1)
		{
			FS_Manifest_Free(man);
			return NULL;
		}
	}
	if (!man->installation)
	{	//every manifest should have an internal name specified, so we can guess the correct basedir
		//if we don't recognise it, then we'll typically prompt (or just use the working directory), but always assuming a default at least ensures things are sane.
		//fixme: we should probably fill in the basegame here (and share that logic with the legacy manifest generation code)
#ifdef BRANDING_NAME
		data = Cmd_TokenizeString((char*)"game "STRINGIFY(BRANDING_NAME), false, false);
#else
		data = Cmd_TokenizeString((char*)"game quake", false, false);
#endif
		FS_Manifest_ParseTokens(man);
	}
	if (man->installation)
	{	//if we know about it, fill in some defaults...
		for (i = 0; gamemode_info[i].argname; i++)
		{
			if (!strcmp(man->installation, gamemode_info[i].argname+1))
			{
				FS_Manifest_SetDefaultSettings(man, &gamemode_info[i]);
				break;
			}
		}
	}

	//svnrevision is often '-', which means we can't just use it as a constant.
	ver = revision_number(false);
	if (ver && (man->minver > ver || (man->maxver && man->maxver < ver)))
	{
		FS_Manifest_Free(man);
		return NULL;
	}
	return man;
}

ftemanifest_t *FS_Manifest_ReadSystem(const char *fname, const char *basedir)
{
	ftemanifest_t *man = NULL;
	vfsfile_t *f;
	f = VFSOS_Open(fname, "rb");
	if (f)
	{
		size_t len = VFS_GETLEN(f);
		char *fdata = BZ_Malloc(len+1);
		if (fdata)
		{
			VFS_READ(f, fdata, len);
			fdata[len] = 0;
			man = FS_Manifest_ReadMem(fname, basedir, fdata);
			if (man)
				man->security = MANIFEST_SECURITY_DEFAULT;
			BZ_Free(fdata);
		}
		VFS_CLOSE(f);
	}
	return man;
}
//reads eg $homedir/$moddir.fmf or $basedir/$moddir.fmf as appropriate.
ftemanifest_t *FS_Manifest_ReadMod(const char *moddir)
{
	ftemanifest_t *man = NULL;
	char path[MAX_OSPATH];
	if (*moddir)
	{
		//check the homedir, which is a little messy when manifests might disallow themselves...
		if (!man && com_homepathusable)
		{
			Q_snprintfz(path, sizeof(path), "%s%s", com_homepath, moddir);
			COM_RequireExtension(path, ".fmf", sizeof(path));
			man = FS_Manifest_ReadSystem(path, com_gamepath);
			if (man && man->homedirtype == MANIFEST_NOHOMEDIR)
			{
				FS_Manifest_Free(man);	//manifest doesn't like itself... pretend to not find it.
				man = NULL;
			}
		}

		if (!man)
		{
			Q_snprintfz(path, sizeof(path), "%s%s", com_gamepath, moddir);
			COM_RequireExtension(path, ".fmf", sizeof(path));
			man = FS_Manifest_ReadSystem(path, com_gamepath);
		}
	}
	return man;
}

//======================================================================================================


static char *fs_loadedcommand;			//execed once all packages are (down)loaded
ftemanifest_t	*fs_manifest;	//currently active manifest.
static searchpath_t	*com_searchpaths;
static searchpath_t	*com_purepaths;
static searchpath_t	*com_base_searchpaths;	// without gamedirs

static int fs_puremode;				//0=deprioritise pure, 1=prioritise pure, 2=pure only.
static char *fs_refnames;			//list of allowed packages
static char *fs_refcrcs;			//list of crcs for those packages. one token per package.
static char *fs_purenames;			//list of allowed packages
static char *fs_purecrcs;			//list of crcs for those packages. one token per package.
static unsigned int fs_pureseed;	//used as a key so the server knows we're obeying. completely unreliable/redundant in an open source project, but needed for q3 network compat.

char *FS_AbbreviateSize(char *buf, size_t bufsize, qofs_t fsize)
{
	//caps mean kibi instead of kilo, and bytes not bits.
	if (fsize > 512.0*1024*1024*1024)
		Q_snprintfz(buf, bufsize, "%gTB", fsize/(1024.0*1024*1024*1024));
	else if (fsize > 512.0*1024*1024)
		Q_snprintfz(buf, bufsize, "%gGB", fsize/(1024.0*1024*1024));
	else if (fsize > 512.0*1024)
		Q_snprintfz(buf, bufsize, "%gMB", fsize/(1024.0*1024));
	else if (fsize > 512.0)
		Q_snprintfz(buf, bufsize, "%gKB", fsize/1024.0);
	else
		Q_snprintfz(buf, bufsize, "%"PRIuQOFS"B", fsize);
	return buf;
}

int QDECL COM_FileSize(const char *path)
{
	flocation_t loc;
	if (FS_FLocateFile(path, FSLF_IFFOUND, &loc))
		return loc.len;
	else
		return -1;
}

//appends a / on the end of the directory if it does not already have one.
static void FS_CleanDir(char *out, int outlen)
{
	int olen = strlen(out);
	if (!olen || olen >= outlen-1)
		return;

	if (out[olen-1] == '\\')
		out[olen-1] = '/';
	else if (out[olen-1] != '/')
	{
		out[olen+1] = '\0';
		out[olen] = '/';
	}
}

/*
============
COM_Path_f

============
*/
static void COM_PathLine(searchpath_t *s)
{
	char displaypath[MAX_OSPATH];
	char *col = "";
	if (s->flags&SPF_ISDIR)
		col = S_COLOR_GREEN;
	else if (s->flags&SPF_COPYPROTECTED)
		col = S_COLOR_BLUE;
	else
		col = S_COLOR_CYAN;
	if (s->flags&SPF_VIRTUAL)
		Q_strncpyz(displaypath, s->logicalpath, sizeof(displaypath));
	else
		FS_DisplayPath(s->logicalpath, FS_SYSTEM, displaypath,sizeof(displaypath));
	Con_Printf(" %s" U8("%s")"  %s%s%s%s%s%s%s%s\n", col, displaypath,
		(s->flags & SPF_REFERENCED)?"^[(ref)\\tip\\Referenced\\desc\\Package will auto-download to clients^]":"",
		(s->flags & SPF_TEMPORARY)?"^[(temp)\\tip\\Temporary\\desc\\Flushed on map change^]":"",
		(s->flags & SPF_SERVER)?"^[(srv)\\tip\\Server-Specified\\desc\\Loaded to match the server, closed on disconnect^]":"",
		(s->flags & SPF_COPYPROTECTED)?"^[(c)\\tip\\Copyrighted\\desc\\Copy-Protected and is not downloadable^]":"",
		(s->flags & SPF_EXPLICIT)?"^[(e)\\tip\\Explicit\\desc\\Loaded explicitly by the gamedir^]":"",
		(s->flags & SPF_UNTRUSTED)?"^[(u)\\tip\\Untrusted\\desc\\Configs and scripts will not be given access to passwords^]":"",
		(s->flags & SPF_WRITABLE)?"^[(w)\\tip\\Writable\\desc\\We can probably write here^]":"",
		(s->handle->GeneratePureCRC)?va("^[(h)\\tip\\Hash: %x^]", s->crc_check):"");
}
qboolean FS_GameIsInitialised(void)
{
	if (!com_searchpaths && !com_purepaths)
		return false;
	return true;
}
static void COM_Path_f (void)
{
	searchpath_t	*s;

	if (!FS_GameIsInitialised())
	{
		Con_Printf("File system not initialised\n");
		Con_Printf("gamedirfile: \"%s\"\n", gamedirfile);
		Con_Printf("pubgamedirfile: \"%s\"\n", pubgamedirfile);
		Con_Printf("com_gamepath: \"%s\"\n", com_gamepath);
		Con_Printf("com_homepath: \"%s\" (enabled: %s, usable: %s)\n", com_homepath, com_homepathenabled?"yes":"no", com_homepathusable?"yes":"no");
//		Con_Printf("com_configdir: \"%s\"\n", com_configdir);
		if (fs_manifest)
			FS_Manifest_Print(fs_manifest);
		return;
	}

	if (fs_hidesyspaths.ival)
	{
		if (isDedicated)
			Con_Printf("External paths are hidden, ^[fs_hidesyspaths 0^7 to unhide\\type\\set fs_hidesyspaths 0;path%s^]\n", Cmd_LinkTag(NULL, NULL));
		else
			Con_Printf("External paths are hidden, ^[click to unhide\\type\\set fs_hidesyspaths 0;path%s^]\n", Cmd_LinkTag(NULL, NULL));
	}

	if (com_purepaths || fs_puremode)
	{
		Con_Printf ("Pure paths:\n");
		for (s=com_purepaths ; s ; s=s->nextpure)
		{
			COM_PathLine(s);
		}
		if (fs_puremode == 2)
			Con_Printf ("Inactive paths:\n");
		else
			Con_Printf ("Impure paths:\n");
	}
	else
		Con_TPrintf ("Current search path:\n");


	for (s=com_searchpaths ; s ; s=s->next)
	{
		if (s == com_base_searchpaths)
			Con_Printf (" ----------\n");

		COM_PathLine(s);
	}



	if (fs_purenames && fs_purecrcs)
	{
		char crctok[64];
		char nametok[MAX_QPATH];

		int crc;
		char *pc = fs_purecrcs;
		char *pn = fs_purenames;
		for (;;)
		{
			pc = COM_ParseOut(pc, crctok, sizeof(crctok));
			pn = COM_ParseOut(pn, nametok, sizeof(nametok));
			if (!pc || !pn)
				break;
			crc = strtoul(crctok, NULL, 0);

			for (s=com_searchpaths ; s ; s=s->next)
			{
				if (s && s->crc_check == crc)
					break;
			}
			if (!s)
			{
				COM_DefaultExtension(nametok, ".pk3", sizeof(nametok));
				if (*nametok == '*')
					Con_Printf(CON_ERROR "MISSING: " U8("%s")"  (%x)\n", nametok+1, crc);
				else
					Con_Printf(CON_WARNING "MISSING: " U8("%s")"  (%x)\n", nametok, crc);
			}
		}
	}
}


/*
============
COM_Dir_f

============
*/
static int QDECL COM_Dir_List(const char *name, qofs_t size, time_t mtime, void *parm, searchpathfuncs_t *spath)
{
	searchpath_t	*s;
	const char *ext;
	char link[512];
	char pkgname[MAX_OSPATH];
	char szbuf[16];
	char *colour;
	flocation_t loc;
	for (s=com_searchpaths ; s ; s=s->next)
	{
		if (s->handle == spath)
			break;
	}

	if (*name && name[strlen(name)-1] == '/')
	{
		colour = "^7";	//superseeded
		Q_snprintfz(link, sizeof(link), "\\tip\\Scan Sub-Directory\\dir\\%s*", name);
	}
	else if (!FS_FLocateFile(name, FSLF_IFFOUND, &loc))
	{
		colour = "^1";	//superseeded
		Q_snprintfz(link, sizeof(link), "\\tip\\flocate error");
	}
	else if (loc.search->handle == spath || (fs_allowfileuri&&loc.search == fs_allowfileuri))
	{
		colour = "^2";

		ext = COM_GetFileExtension(name, NULL);
		if (!Q_strcasecmp(ext, ".gz") || !Q_strcasecmp(ext, ".xz"))
			ext = COM_GetFileExtension(name, ext);
		if (*ext == '.')
		{
			ext++;
			if (strchr(ext, '.'))
			{
				COM_StripAllExtensions(ext, link, sizeof(link));
				ext = link;
			}
		}

		if ((!Q_strcasecmp(ext, "bsp") || !Q_strcasecmp(ext, "d3dbsp") || !Q_strcasecmp(ext, "map") || !Q_strcasecmp(ext, "hmp")) && !strncmp(name, "maps/", 5) && strncmp(name, "maps/b_", 7))
		{
			Q_snprintfz(link, sizeof(link), "\\tip\\Change Map\\map\\%s", name+5);
			colour = "^4";	//disconnects
		}
#if !defined(NOBUILTINMENUS) && !defined(MINIMAL)
		else if (!Q_strcasecmp(ext, "bsp") || !Q_strcasecmp(ext, "spr") || !Q_strcasecmp(ext, "sp2") || !Q_strcasecmp(ext, "mdl") || !Q_strcasecmp(ext, "md3") || !Q_strcasecmp(ext, "iqm") ||
				 !Q_strcasecmp(ext, "vvm") || !Q_strcasecmp(ext, "psk") || !Q_strcasecmp(ext, "dpm") || !Q_strcasecmp(ext, "zym") || !Q_strcasecmp(ext, "md5mesh") ||
				 !Q_strcasecmp(ext, "mdx") || !Q_strcasecmp(ext, "md2") || !Q_strcasecmp(ext, "obj") || !Q_strcasecmp(ext, "mds") || !Q_strcasecmp(ext, "mdc") ||
				 !Q_strcasecmp(ext, "md5anim") || !Q_strcasecmp(ext, "gltf") || !Q_strcasecmp(ext, "glb") || !Q_strcasecmp(ext, "ase") || !Q_strcasecmp(ext, "lwo") ||
				 ((!Q_strncasecmp(name, "xmodel/", 7)||!Q_strncasecmp(name, "xanim/", 6)) && !Q_strcasecmp(ext, ""))	//urgh
				 )
			Q_snprintfz(link, sizeof(link), "\\tip\\Open in Model Viewer\\modelviewer\\%s", name);
#endif
#ifdef TEXTEDITOR
		else if (!Q_strcasecmp(ext, "qc") || !Q_strcasecmp(ext, "src") || !Q_strcasecmp(ext, "qh") || !Q_strcasecmp(ext, "h") || !Q_strcasecmp(ext, "c") ||
				!Q_strcasecmp(ext, "cfg") || !Q_strcasecmp(ext, "rc") ||
				!Q_strcasecmp(ext, "txt") || !Q_strcasecmp(ext, "log") ||
				!Q_strcasecmp(ext, "ent") || !Q_strcasecmp(ext, "rtlights") ||
				!Q_strcasecmp(ext, "glsl") || !Q_strcasecmp(ext, "hlsl") ||
				!Q_strcasecmp(ext, "shader") || !Q_strcasecmp(ext, "framegroups") ||
				!Q_strcasecmp(ext, "vmt") || !Q_strcasecmp(ext, "skin"))
			Q_snprintfz(link, sizeof(link), "\\tip\\Open in Text Editor\\edit\\%s", name);
#endif
		else if (!Q_strcasecmp(ext, "tga") || !Q_strcasecmp(ext, "png") || !Q_strcasecmp(ext, "jpg") || !Q_strcasecmp(ext, "jpeg")|| !Q_strcasecmp(ext, "lmp") || !Q_strcasecmp(ext, "ico") ||
				 !Q_strcasecmp(ext, "pcx") || !Q_strcasecmp(ext, "bmp") || !Q_strcasecmp(ext, "dds") || !Q_strcasecmp(ext, "ktx") || !Q_strcasecmp(ext, "ktx2")|| !Q_strcasecmp(ext, "vtf") ||
				 !Q_strcasecmp(ext, "astc")|| !Q_strcasecmp(ext, "htga")|| !Q_strcasecmp(ext, "exr") || !Q_strcasecmp(ext, "xcf") || !Q_strcasecmp(ext, "psd") || !Q_strcasecmp(ext, "iwi") ||
				 !Q_strcasecmp(ext, "pbm") || !Q_strcasecmp(ext, "ppm") || !Q_strcasecmp(ext, "pgm") || !Q_strcasecmp(ext, "pam") || !Q_strcasecmp(ext, "pfm") || !Q_strcasecmp(ext, "hdr") ||
				 !Q_strcasecmp(ext, "wal") )
		{
			//FIXME: image replacements are getting in the way here.
			Q_snprintfz(link, sizeof(link), "\\tiprawimg\\%s\\tip\\(note: image replacement rules are context-dependant, including base path, sub path, extension, or complete replacement via a shader)", name);
			colour = "^6";	//shown on mouseover
		}
		else if (!Q_strcasecmp(ext, "qwd") || !Q_strcasecmp(ext, "dem") || !Q_strcasecmp(ext, "mvd") || !Q_strcasecmp(ext, "dm2"))
		{
			Q_snprintfz(link, sizeof(link), "\\tip\\Play Demo\\demo\\%s", name);
			colour = "^4";	//disconnects
		}
		else if (!Q_strcasecmp(ext, "roq") || !Q_strcasecmp(ext, "cin") || !Q_strcasecmp(ext, "avi") || !Q_strcasecmp(ext, "mp4") || !Q_strcasecmp(ext, "mkv") || !Q_strcasecmp(ext, "ogv"))
			Q_snprintfz(link, sizeof(link), "\\tip\\Play Film\\film\\%s", name);
		else if (!Q_strcasecmp(ext, "wav") || !Q_strcasecmp(ext, "ogg") || !Q_strcasecmp(ext, "mp3") || !Q_strcasecmp(ext, "opus") || !Q_strcasecmp(ext, "flac"))
			Q_snprintfz(link, sizeof(link), "\\tip\\Play Audio\\playaudio\\%s", name);
		else
		{
			colour = "^3";	//nothing
			*link = 0;
		}
	}
	else
	{
		char *gah;
		if (FS_DisplayPath(loc.search->logicalpath, FS_SYSTEM, pkgname,sizeof(pkgname)))
			;
		else
			Q_strncpyz(pkgname, loc.search->purepath, sizeof(pkgname));

		colour = "^1";	//superseeded
		Q_snprintfz(link, sizeof(link), "\\tip\\overriden by file from %s", pkgname);
		gah = link + 20;	//whatever
		while ((gah = strchr(gah, '\\')))
			*gah = '/';
	}

	if (s && FS_DisplayPath(s->logicalpath, FS_SYSTEM, pkgname,sizeof(pkgname)))
		;
	else
		Q_strncpyz(pkgname, "??", sizeof(pkgname));

	Con_Printf(U8("(%s) ^[%s%s%s^] \t^h(%s)\n"), FS_AbbreviateSize(szbuf,sizeof(szbuf), size), colour, name, link, pkgname);
	return 1;
}

static void COM_Dir_f (void)
{
	char match[MAX_QPATH];

	if (Cmd_Argc()>1)
		Q_strncpyz(match, Cmd_Argv(1), sizeof(match));
	else
		Q_strncpyz(match, "*", sizeof(match));

	if (Cmd_Argc()>2)
	{
		Q_strncatz(match, "/*.", sizeof(match));
		Q_strncatz(match, Cmd_Argv(2), sizeof(match));
	}
//	else
//		strncat(match, "/*", sizeof(match)-1);

	COM_EnumerateFiles(match, COM_Dir_List, NULL);
}

/*
============
COM_Locate_f

============
*/
static void COM_Locate_f (void)
{
	char pkgname[MAX_OSPATH];
	flocation_t loc;
	char *f = Cmd_Argv(1);
	if (strchr(f, '^'))	//fte's filesystem is assumed to be utf-8, but that doesn't mean that console input is. and I'm too lazy to utf-8ify the string (in part because markup can be used to exploit ascii assumptions).
		Con_Printf("Warning: filename contains markup. If this is because of unicode, set com_parseutf8 1\n");
	if (FS_FLocateFile(f, FSLF_IFFOUND, &loc))
	{
		if (FS_DisplayPath(loc.search->logicalpath, FS_SYSTEM, pkgname,sizeof(pkgname)))
			;
		else
			Q_strncpyz(pkgname, "??", sizeof(pkgname));
		if (!*loc.rawname)
		{
			Con_Printf("File is %u bytes compressed inside "U8("%s")"\n", (unsigned)loc.len, pkgname);
		}
		else
		{
			Con_Printf("Inside "U8("%s")" (%u bytes)\n  "U8("%s")"\n", loc.rawname, (unsigned)loc.len, pkgname);
		}
	}
	else
		Con_Printf("Not found\n");
}

//A writable-file filter that hashes everything written through it and fails the CLOSE if
//either the size or the digest disagrees with what was promised. Because the failure lands
//on VFS_CLOSE, a caller that checks the close result can never promote a bad file.
//
//quakers: this lived in client/m_download.c as a static, but it is a generic VFS write
//filter with no package-manager knowledge, and the in-game updater needs the identical
//guarantee for its downloads. Moved here rather than duplicated -- one implementation means
//`pkg` and the updater cannot drift apart on what "verified" means.
typedef struct {
	vfsfile_t pub;
	vfsfile_t *f;
	hashfunc_t *hashfunc;
	qofs_t sz;
	qofs_t needsize;
	qboolean fail;
	qbyte need[DIGEST_MAXSIZE];
	char *fname;
	qbyte ctx[1];
} hashfile_t;
static int QDECL HashFile_WriteBytes (struct vfsfile_s *file, const void *buffer, int bytestowrite)
{
	hashfile_t *f = (hashfile_t*)file;
	f->hashfunc->process(f->ctx, buffer, bytestowrite);
	if (bytestowrite != VFS_WRITE(f->f, buffer, bytestowrite))
		f->fail = true;	//something went wrong.
	if (f->fail)
		return -1;	//error! abort! fail! give up!
	f->sz += bytestowrite;
	return bytestowrite;
}
static void QDECL HashFile_Flush (struct vfsfile_s *file)
{
	hashfile_t *f = (hashfile_t*)file;
	VFS_FLUSH(f->f);
}
static qboolean QDECL HashFile_Close (struct vfsfile_s *file)
{
	qbyte digest[DIGEST_MAXSIZE];
	hashfile_t *f = (hashfile_t*)file;
	if (!VFS_CLOSE(f->f))
		f->fail = true;	//something went wrong.
	f->f = NULL;

	f->hashfunc->terminate(digest, f->ctx);
	if (f->fail)
		Con_Printf("Filesystem problem saving %s during download\n", f->fname);	//don't error if we failed on actual disk problems
	else if (f->sz != f->needsize)
	{
		Con_Printf("Download truncated: %s\n", f->fname);	//don't error if we failed on actual disk problems
		f->fail = true;
	}
	else if (memcmp(digest, f->need, f->hashfunc->digestsize))
	{
		qbyte base64[(DIGEST_MAXSIZE*2)+16];
		Con_Printf("Invalid hash for downloaded file %s, try again later?\n", f->fname);

		//print in whatever encoding the source of the hash used, so the two strings can
		//actually be eyeballed against the manifest/packagelist they came from.
		if (f->hashfunc == &hash_sha1 || f->hashfunc == &hash_blake2b_256)
		{
			base64[Base16_EncodeBlock(digest, f->hashfunc->digestsize, base64, sizeof(base64)-1)] = 0;
			Con_Printf("%s vs ", base64);
			base64[Base16_EncodeBlock(f->need, f->hashfunc->digestsize, base64, sizeof(base64)-1)] = 0;
			Con_Printf("%s\n", base64);
		}
		else
		{
			base64[Base64_EncodeBlock(digest, f->hashfunc->digestsize, base64, sizeof(base64)-1)] = 0;
			Con_Printf("%s vs ", base64);
			base64[Base64_EncodeBlock(f->need, f->hashfunc->digestsize, base64, sizeof(base64)-1)] = 0;
			Con_Printf("%s\n", base64);
		}
		f->fail = true;
	}

	return !f->fail;	//true if all okay!
}
vfsfile_t *FS_Hash_ValidateWrites(vfsfile_t *f, const char *fname, qofs_t needsize, hashfunc_t *hashfunc, const char *hash)
{	//wraps a writable file with a layer that'll cause failures when the hash differs from what we expect.
	if (f)
	{
		hashfile_t *n = Z_Malloc(sizeof(*n) + hashfunc->contextsize + strlen(fname));
		n->pub.WriteBytes = HashFile_WriteBytes;
		n->pub.Flush = HashFile_Flush;
		n->pub.Close = HashFile_Close;
		n->pub.seekstyle = SS_UNSEEKABLE;
		n->f = f;
		n->hashfunc = hashfunc;
		n->fname = n->ctx+hashfunc->contextsize;
		strcpy(n->fname, fname);
		n->needsize = needsize;
		Base16_DecodeBlock(hash, n->need, sizeof(n->need));
		n->fail = false;

		n->hashfunc->init(n->ctx);

		f = &n->pub;
	}
	return f;
}

// Operator-only native lookup component, not a complete canonical-world witness.
#define FS_TAS_LOOKUP_PATHS 128
static qboolean FS_TASLookupHex(const char *in, char *out, size_t size)
{
	static const char digits[] = "0123456789abcdef";
	size_t i, len = strlen(in);
	if (len > (size-1)/2)
		return false;
	if (!len)
	{
		Q_strncpyz(out, "-", size);
		return true;
	}
	for (i = 0; i < len; i++)
	{
		out[i*2] = digits[(unsigned char)in[i] >> 4];
		out[i*2+1] = digits[(unsigned char)in[i] & 15];
	}
	out[len*2] = 0;
	return true;
}
static unsigned int FS_TASLookupPathId(searchpath_t *path, searchpath_t **paths, unsigned int count)
{
	unsigned int i;
	for (i = 0; i < count; i++)
		if (paths[i] == path)
			return i+1;
	return 0;
}
static qboolean FS_TASLookupName(const char *name)
{
	const char *part = name, *p;
	size_t len = name?strlen(name):0;
	if (!len || len >= MAX_OSPATH || *name == '/')
		return false;
	for (p = name; ; p++)
	{
		if (*p && ((unsigned char)*p < 32 || *p == '\\' || *p == ':' || *p == 127))
			return false;
		if (*p == '/' || !*p)
		{
			if (p == part || (p-part == 1 && *part == '.') || (p-part == 2 && part[0] == '.' && part[1] == '.'))
				return false;
			if (!*p)
				return true;
			part = p+1;
		}
	}
}
static qboolean try_snprintf(char *buffer, size_t size, const char *format, ...);
// A policy component only; full native discovery/backing witness is separately required.
static qboolean FS_TASCanonical(const char *name, char *out, size_t size)
{
#ifdef __linux__
	char path[MAX_OSPATH], suffix[MAX_OSPATH] = "", joined[MAX_OSPATH];
	char *resolved, *slash;
	size_t i, len = strlen(name), used = 0;
	if (!len || len >= sizeof(path) || *name != '/') return false;
	for (i = 0; i < len; i++)
	{
		if (name[i] == '/' && used && path[used-1] == '/') continue;
		path[used++] = name[i];
	}
	path[len = used] = 0;
	while (len > 1 && path[len-1] == '/') path[--len] = 0;
	if (len == 1 || !FS_TASLookupName(path+1)) return false;
	for (;;)
	{
		resolved = realpath(path, NULL);
		if (resolved) break;
		if (errno != ENOENT) return false;
		slash = strrchr(path, '/');
		if (!slash || !slash[1] || !try_snprintf(joined, sizeof(joined), "%s%s", slash, suffix)) return false;
		Q_strncpyz(suffix, joined, sizeof(suffix));
		if (slash == path) path[1] = 0;
		else *slash = 0;
	}
	if (!try_snprintf(out, size, "%s%s", resolved, (!strcmp(resolved,"/") && *suffix)?suffix+1:suffix))
	{
		free(resolved);
		return false;
	}
	free(resolved);
	return true;
#else
	return false;
#endif
}
static void FS_TASPolicyInit(void)
{
	int i, world = COM_CheckParm("-tas-vfs-world");
	unsigned int kind, worlds = 0;
	const char *p;
	if (fs_tas_policy_init) return;
	fs_tas_policy_init = true;
	if (!world) return;
	fs_tas_policy_enabled = true;
#ifndef __linux__
	fs_tas_policy_error = "policy_platform";
	return;
#endif
	if (world+1 >= com_argc || strlen(com_argv[world+1]) >= MAX_QPATH || !FS_TASLookupName(com_argv[world+1]))
	{
		fs_tas_policy_error = "policy_map";
		return;
	}
	for (p = com_argv[world+1]; *p; p++)
		if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || *p == '.'))
		{
			fs_tas_policy_error = "policy_map";
			return;
		}
	Q_snprintfz(fs_tas_worldfile, sizeof(fs_tas_worldfile), "maps/%s.bsp", com_argv[world+1]);
	for (i = 1; i < com_argc; i++)
	{
		if (!strcmp(com_argv[i], "-tas-vfs-world"))
		{
			if (++worlds > 1) { fs_tas_policy_error = "policy_flags"; return; }
			i++;
			continue;
		}
		kind = !strcmp(com_argv[i], "-tas-vfs-root")?1:!strcmp(com_argv[i], "-tas-vfs-private")?2:!strcmp(com_argv[i], "-tas-vfs-file")?3:0;
		if (!kind) continue;
		if (++i >= com_argc || fs_tas_rootcount == countof(fs_tas_roots) ||
			!FS_TASCanonical(com_argv[i], fs_tas_roots[fs_tas_rootcount].name, sizeof(fs_tas_roots[0].name)))
		{
			fs_tas_policy_error = "policy_roots";
			return;
		}
		fs_tas_roots[fs_tas_rootcount++].kind = kind;
	}
	if (!fs_tas_rootcount) { fs_tas_policy_error = "policy_roots"; return; }
	fs_tas_policy_mutex = Sys_CreateMutex();
	if (!fs_tas_policy_mutex) fs_tas_policy_error = "policy_mutex";
}
static void FS_TASPolicyLatchPath(const char *reason, const char *path)
{
	if (!fs_tas_policy_mutex) return; // immutable bootstrap/platform error already holds
	Sys_LockMutex(fs_tas_policy_mutex);
	if (!fs_tas_policy_error)
	{
		fs_tas_policy_error = reason;
		Q_strncpyz(fs_tas_policy_detail, path?path:"", sizeof(fs_tas_policy_detail));
	}
	Sys_UnlockMutex(fs_tas_policy_mutex);
}
static void FS_TASPolicyLatch(const char *reason)
{
	FS_TASPolicyLatchPath(reason,NULL);
}
static void FS_TASPolicyDetail(void)
{
	char path[MAX_OSPATH], hex[MAX_OSPATH*2+1];
	if (!fs_tas_policy_mutex) return;
	Sys_LockMutex(fs_tas_policy_mutex);
	Q_strncpyz(path,fs_tas_policy_detail,sizeof(path));
	Sys_UnlockMutex(fs_tas_policy_mutex);
	// Only operator component commands export this; never print recursively in IO.
	if (*path && FS_TASLookupHex(path,hex,sizeof(hex)))
		Con_Printf("TASVFSPOLICY 1 detail %s\n",hex);
}
static const char *FS_TASPolicyError(void)
{
	const char *reason;
	FS_TASPolicyInit();
	if (!fs_tas_policy_mutex) return fs_tas_policy_error;
	Sys_LockMutex(fs_tas_policy_mutex);
	reason = fs_tas_policy_error;
	Sys_UnlockMutex(fs_tas_policy_mutex);
	return reason;
}
static int FS_TASPhysicalRoot(const char *name, char *path, size_t size)
{
	unsigned int i;
	int best = -1;
	size_t len, longest = 0;
	if (!FS_TASCanonical(name, path, size)) return -1;
	for (i = 0; i < fs_tas_rootcount; i++)
	{
		len = strlen(fs_tas_roots[i].name);
		if (len < longest || strncmp(path, fs_tas_roots[i].name, len)) continue;
		if (path[len] && (fs_tas_roots[i].kind == 3 || path[len] != '/')) continue;
		if (len == longest && best >= 0 && fs_tas_roots[best].kind != fs_tas_roots[i].kind) return -1;
		best = i;
		longest = len;
	}
	return best;
}
static unsigned int FS_TASPhysicalClass(const char *name)
{
	char path[MAX_OSPATH];
	int root = FS_TASPhysicalRoot(name, path, sizeof(path));
	return root < 0 ? 0 : fs_tas_roots[root].kind;
}
static qboolean FS_TASBackingName(const char *name)
{
	const char *ext = COM_GetFileExtension(name,NULL);
	unsigned int i;
	if (*ext++ != '.') return false;
	// Use the actual native discovery catalogue, including QuakeEX.kpf probes.
	for (i = 0; i < countof(searchpathformats); i++)
		if (searchpathformats[i].extension && searchpathformats[i].OpenNew)
			if (!Q_strcasecmp(ext,searchpathformats[i].extension)) return true;
	return false;
}
// Native map commands probe these before selecting the target BSP. They must
// remain absent, not grant permission to read another map representation.
static const char *fs_tas_map_probes[] = {"%s","maps/%s","maps/%s.d3dbsp","maps/mp/%s.bsp","maps/mp/%s.d3dbsp","maps/%s.cm","maps/%s.hmp","maps/%s.bsp.gz","maps/%s.bsp.xz"};
static qboolean FS_TASMapProbeName(unsigned int index, char *out, size_t size)
{
	char leaf[MAX_OSPATH];
	size_t len = strlen(fs_tas_worldfile);
	if (index >= countof(fs_tas_map_probes) || len < 10 || strncmp(fs_tas_worldfile,"maps/",5) || strcmp(fs_tas_worldfile+len-4,".bsp")) return false;
	memcpy(leaf,fs_tas_worldfile+5,len-9);
	leaf[len-9] = 0;
	return try_snprintf(out,size,fs_tas_map_probes[index],leaf);
}
static qboolean FS_TASMapProbe(const char *name)
{
	char probe[MAX_OSPATH];
	unsigned int i;
	for (i = 0; i < countof(fs_tas_map_probes); i++)
		if (FS_TASMapProbeName(i,probe,sizeof(probe)) && !strcmp(name,probe)) return true;
	return false;
}
// Keep exact control names shared with the exporter: even absent probes must
// be classified, and adding a query must not create a sticky unknown-name error.
static const char fs_tas_native_probe[] = "qwprogs.so";
static const char *fs_tas_data_queries[] = {"maplist.txt","common.default.po","qwprogs.dat.default.po","csprogs.dat.default.po","menu.dat.default.po","progs.dat.default.po","csqcprogs.dat.default.po","fteadd.dat.default.po","q2bsp.dat.default.po","q3bsp.dat.default.po","doombsp.dat.default.po","hlbsp.dat.default.po"};
static const char *fs_tas_queries[] = {"qwprogs.dat","csprogs.dat","menu.dat","progs.dat","csqcprogs.dat","default.cfg","quake.rc","autoexec.cfg","server.cfg","cfg/default.cfg","cfg/lobby/mode_surf.cfg","cfg/lobby/mode_bhop.cfg","data/mapmeta.txt","mapmeta.txt","data/mapdeps.txt","mapdeps.txt","data/mapdeps.net.txt","mapdeps.net.txt","qwprogs.qvm","vm/qagame.qvm","vm/cgame.qvm","vm/ui.qvm",fs_tas_native_probe,"data/maps/tiers.txt","maps/tiers.txt","qwprogs.lno","csprogs.lno","menu.lno","progs.lno","csqcprogs.lno","fte_bimap.txt","mod.gam","fteadd.dat","q2bsp.dat","q3bsp.dat","doombsp.dat","hlbsp.dat","fteadd.lno","q2bsp.lno","q3bsp.lno","doombsp.lno","hlbsp.lno","gibfiltr.cfg","impfiltr.cfg"};
static const char *fs_tas_asset_prefixes[] = {"models/", "materials/", "textures/", "sound/", "gfx/", "particles/", "glsl/", "scripts/", "progs/", "sprites/"};
// 1: private runtime/rules; 2: world/assets; 3: negative-only probe; 0: unsupported.
static unsigned int FS_TASNameClass(const char *name)
{
	static const char *runtime[] = {"verify.cfg", "fs_addons.txt"};
	static const char *sidecars[] = {".phy", ".phs", ".ent", ".edo", ".entities", ".lit", ".vis", ".rtlights", ".bspx", ".lux", ".loc"};
	const char *ext;
	unsigned int i;
	size_t stem;
	if (!FS_TASLookupName(name)) return 0;
	ext = COM_GetFileExtension(name, NULL);
	if (!Q_strcasecmp(ext, ".bsp")) return !strcmp(name, fs_tas_worldfile)?2:(FS_TASMapProbe(name)?3:0);
	for (i = 0; i < countof(fs_tas_asset_prefixes); i++)
		if (!Q_strncasecmp(name, fs_tas_asset_prefixes[i], strlen(fs_tas_asset_prefixes[i])))
			return (!Q_strcasecmp(ext,".dat") || !Q_strcasecmp(ext,".cfg") || !Q_strcasecmp(ext,".qvm") || !Q_strcasecmp(ext,".wasm"))?1:2;
	stem = strlen(fs_tas_worldfile)-4;
	if (!strncmp(name, fs_tas_worldfile, stem))
		for (i = 0; i < countof(sidecars); i++)
			if (!strcmp(name+stem, sidecars[i])) return 2;
	if (!strcmp(name,fs_tas_native_probe)) return 3;
	for (i = 0; i < countof(fs_tas_data_queries); i++)
		if (!strcmp(name,fs_tas_data_queries[i])) return 2;
	for (i = 0; i < countof(fs_tas_queries); i++)
		if (!strcmp(name, fs_tas_queries[i])) return 1;
	for (i = 0; i < countof(runtime); i++)
		if (!strcmp(name, runtime[i])) return 1;
	if (!strncmp(name,"data/",5) || !strncmp(name,"logs/",5) || !strncmp(name,"downloads/csprogsvers/",sizeof("downloads/csprogsvers/")-1)) return 1;
	if (!strncmp(name,"cfg/",4)) return 1;
	if (!strncmp(name,"maps/zones/",11))
	{
		const char *map = strrchr(name,'/');
		if (map && !strncmp(map+1, fs_tas_worldfile+5, stem-5) && !strcmp(map+1+stem-5,".json")) return 1;
	}
	if (!strncmp(name,"maps/settings/local/",20))
	{
		const char *map = strrchr(name,'/');
		if (map && !strncmp(map+1, fs_tas_worldfile+5, stem-5) && !strcmp(map+1+stem-5,".cfg")) return 1;
	}
	return FS_TASMapProbe(name)?3:0;
}
// Only native byte export uses this purpose; ordinary code reads keep class 1.
static qboolean FS_TASCodeAsset(const char *name)
{
	unsigned int i;
	if (!fs_tas_policy_enabled || !fs_tas_policy_began || FS_TASNameClass(name) != 1) return false;
	for (i = 0; i < countof(fs_tas_asset_prefixes); i++)
		if (!Q_strncasecmp(name,fs_tas_asset_prefixes[i],strlen(fs_tas_asset_prefixes[i]))) return true;
	return false;
}
static qboolean FS_TASCheckName(const char *name)
{
	if (!fs_tas_policy_enabled || !fs_tas_policy_began) return true;
	if (FS_TASPolicyError()) return false;
	if (FS_TASNameClass(name)) return true;
	FS_TASPolicyLatchPath("policy_logical",name);
	return false;
}
static qboolean FS_TASCheckSelectionPurpose(const char *name, searchpath_t *source, qboolean readonly_asset)
{
#ifdef __linux__
	char full[MAX_OSPATH], physical[MAX_OSPATH];
#endif
	if (!fs_tas_policy_enabled) return true;
	if (FS_TASPolicyError()) return false;
	if (!FS_TASLookupName(name)) { FS_TASPolicyLatch("policy_logical"); return false; }
	if (!source || !source->origin_policy_bound)
	{
		FS_TASPolicyLatch("policy_provider");
		return false;
	}
	if (fs_tas_policy_began && FS_TASNameClass(name) == 3)
	{
		FS_TASPolicyLatchPath("policy_probe_present",name);
		return false;
	}
	if (!source->origin_policy_private && FS_TASNameClass(name) != 2 && !(readonly_asset && FS_TASCodeAsset(name)))
	{
		if (!fs_tas_policy_began && FS_TASBackingName(name)) return true;
#ifdef __linux__
		// Exact trusted directory files need not be shadowed by a hand-picked copy.
		if (FS_TASNameClass(name) == 1 && source->origin_kind == FSORIGIN_DIRECTORY && !*source->prefix &&
			try_snprintf(full,sizeof(full),"%s/%s",source->origin_root,name) &&
			FS_TASCanonical(full,physical,sizeof(physical)) && FS_TASPhysicalClass(physical) == 3)
			return FS_TASCheckName(name);
#endif
		FS_TASPolicyLatchPath("policy_code_source",name);
		return false;
	}
	return FS_TASCheckName(name);
}
static qboolean FS_TASCheckSelection(const char *name, searchpath_t *source)
{
	return FS_TASCheckSelectionPurpose(name,source,false);
}
#ifdef __linux__
// Directory-backed packages have their own logical root inside the finite ancestor.
static qboolean FS_TASDirectoryAsset(const char *path)
{
	unsigned int i;
	size_t len;
	qboolean allowed = false;
	Sys_LockMutex(fs_tas_policy_mutex);
	for (i = 0; i < countof(fs_tas_directories); i++)
	{
		if (!fs_tas_directories[i].handle || fs_tas_directories[i].kind != 1) continue;
		len = strlen(fs_tas_directories[i].physical);
		if (strncmp(path,fs_tas_directories[i].physical,len) || path[len] != '/') continue;
		if (FS_TASNameClass(path+len+1) == 2) { allowed = true; break; }
	}
	Sys_UnlockMutex(fs_tas_policy_mutex);
	return allowed;
}
#endif
qboolean FS_TASCheckOSOpen(const char *name, const char *mode)
{
#ifdef __linux__
	char path[MAX_OSPATH], absolute[MAX_OSPATH], cwd[MAX_OSPATH];
	const char *relative;
	int root;
	unsigned int kind;
	size_t len, worldlen;
	qboolean writing;
	FS_TASPolicyInit();
	if (!fs_tas_policy_enabled) return true;
	writing = (strchr(mode,'w') || strchr(mode,'a') || strchr(mode,'+')) != 0;
	if (!fs_tas_policy_began && !writing) return true;
	if (*name != '/')
	{
		if (!getcwd(cwd,sizeof(cwd)) || !try_snprintf(absolute,sizeof(absolute),"%s/%s",cwd,name)) goto refused;
		name = absolute;
	}
	root = FS_TASPhysicalRoot(name, path, sizeof(path));
	if (root < 0) goto refused;
	kind = fs_tas_roots[root].kind;
	if (writing)
	{
		if (kind == 2) return true;
		FS_TASPolicyLatchPath("policy_write",name);
		return false;
	}
	if (FS_TASPolicyError()) return false;
	if (!Q_strcasecmp(COM_GetFileExtension(path,NULL),".bsp"))
	{
		len = strlen(path);
		worldlen = strlen(fs_tas_worldfile);
		if (len <= worldlen || path[len-worldlen-1] != '/' || strcmp(path+len-worldlen,fs_tas_worldfile))
		{
			FS_TASPolicyLatchPath("policy_world",name);
			return false;
		}
	}
	if (kind == 2 || kind == 3) return true;
	relative = path + strlen(fs_tas_roots[root].name);
	if (*relative == '/') relative++;
	if (FS_TASNameClass(relative) == 2) return true;
	// These are backing containers, not permission to read their code members.
	if (FS_TASNameClass(relative) == 0 && FS_TASBackingName(relative)) return true;
	if (FS_TASDirectoryAsset(path)) return true;
refused:
	FS_TASPolicyLatchPath("policy_physical",name);
	return false;
#else
	return true; // world mode is already typed-unsupported on this platform
#endif
}
// Explicit native data-open purpose, never an ambient scope or script flag.
qboolean FS_TASCheckOSDataOpen(const char *name, const char *directory, const char *logical)
{
#ifdef __linux__
	char path[MAX_OSPATH], root[MAX_OSPATH], joined[MAX_OSPATH], expected[MAX_OSPATH];
	unsigned int i;
	qboolean registered = false;
	int physical;
	FS_TASPolicyInit();
	if (!fs_tas_policy_enabled) return true;
	if (FS_TASPolicyError()) return false;
	if (!fs_tas_policy_began || !FS_TASCodeAsset(logical)) goto refused;
	if (!FS_TASCanonical(directory,root,sizeof(root))) goto refused;
	Sys_LockMutex(fs_tas_policy_mutex);
	for (i = 0; i < countof(fs_tas_directories); i++)
		if (fs_tas_directories[i].handle &&
			(fs_tas_directories[i].kind == 1 || fs_tas_directories[i].kind == 2) &&
			!strcmp(fs_tas_directories[i].physical,root)) { registered = true; break; }
	Sys_UnlockMutex(fs_tas_policy_mutex);
	if (!registered) goto refused;
	physical = FS_TASPhysicalRoot(name,path,sizeof(path));
	if (physical < 0 || !try_snprintf(joined,sizeof(joined),"%s/%s",root,logical) ||
		!FS_TASCanonical(joined,expected,sizeof(expected)) || strcmp(path,expected) ||
		strncmp(expected,root,strlen(root)) || expected[strlen(root)] != '/') goto refused;
	return true;
refused:
	FS_TASPolicyLatchPath("policy_data_purpose",name);
	return false;
#else
	return false; // native export is Linux-only
#endif
}
void FS_TASNoteDirectory(searchpathfuncs_t *handle, const char *name)
{
#ifdef __linux__
	char physical[MAX_OSPATH], absolute[MAX_OSPATH], cwd[MAX_OSPATH];
	unsigned int i, freeentry = FS_TAS_DIRECTORY_HANDLES, kind;
	FS_TASPolicyInit();
	if (!fs_tas_policy_enabled || !*name || FS_TASPolicyError()) return;
	if (*name != '/')
	{
		if (!getcwd(cwd,sizeof(cwd)) || !try_snprintf(absolute,sizeof(absolute),"%s/%s",cwd,name)) goto refused;
		name = absolute;
	}
	if (!FS_TASCanonical(name,physical,sizeof(physical))) goto refused;
	kind = FS_TASPhysicalClass(physical);
	if (kind != 1 && kind != 2) goto refused;
	Sys_LockMutex(fs_tas_policy_mutex);
	for (i = 0; i < countof(fs_tas_directories); i++)
	{
		if (fs_tas_directories[i].handle == handle) { freeentry = i; break; }
		if (!fs_tas_directories[i].handle) freeentry = i;
	}
	if (freeentry < countof(fs_tas_directories))
	{
		fs_tas_directories[freeentry].handle = handle;
		fs_tas_directories[freeentry].kind = kind;
		Q_strncpyz(fs_tas_directories[freeentry].physical,physical,sizeof(fs_tas_directories[freeentry].physical));
	}
	Sys_UnlockMutex(fs_tas_policy_mutex);
	if (freeentry == FS_TAS_DIRECTORY_HANDLES) FS_TASPolicyLatch("directory_bound");
	return;
refused:
	FS_TASPolicyLatchPath("policy_origin",name);
#endif
}
void FS_TASForgetDirectory(searchpathfuncs_t *handle)
{
#ifdef __linux__
	unsigned int i;
	if (!fs_tas_policy_enabled || !fs_tas_policy_mutex) return;
	Sys_LockMutex(fs_tas_policy_mutex);
	for (i = 0; i < countof(fs_tas_directories); i++)
		if (fs_tas_directories[i].handle == handle)
		{
			memset(&fs_tas_directories[i],0,sizeof(fs_tas_directories[i]));
			break;
		}
	Sys_UnlockMutex(fs_tas_policy_mutex);
#endif
}
#ifdef __linux__
static qboolean FS_TASDirectoryBacking(searchpathfuncs_t *handle, char *physical, size_t size)
{
	unsigned int i;
	qboolean found = false;
	Sys_LockMutex(fs_tas_policy_mutex);
	for (i = 0; i < countof(fs_tas_directories); i++)
		if (fs_tas_directories[i].handle == handle)
		{
			Q_strncpyz(physical,fs_tas_directories[i].physical,size);
			found = true;
			break;
		}
	Sys_UnlockMutex(fs_tas_policy_mutex);
	return found;
}
#endif
qboolean FS_TASNoteFileOpen(const char *name, int fd)
{
#ifdef __linux__
	char physical[MAX_OSPATH], absolute[MAX_OSPATH], cwd[MAX_OSPATH];
	struct stat opened, named;
	fs_tas_input_t input;
	unsigned int i, kind;
	size_t len, worldlen;
	const char *error = NULL;
	FS_TASPolicyInit();
	if (!fs_tas_policy_enabled) return true;
	if (FS_TASPolicyError()) return false;
	if (*name != '/')
	{
		if (!getcwd(cwd,sizeof(cwd)) || !try_snprintf(absolute,sizeof(absolute),"%s/%s",cwd,name)) goto refused;
		name = absolute;
	}
	if (!FS_TASCanonical(name,physical,sizeof(physical))) goto refused;
	kind = FS_TASPhysicalClass(physical);
	if (!kind) goto refused;
	if (!Q_strcasecmp(COM_GetFileExtension(physical,NULL),".bsp"))
	{
		len = strlen(physical);
		worldlen = strlen(fs_tas_worldfile);
		if (len <= worldlen || physical[len-worldlen-1] != '/' || strcmp(physical+len-worldlen,fs_tas_worldfile))
		{
			FS_TASPolicyLatchPath("policy_world",name);
			return false;
		}
	}
	// Private loose inputs are independently frozen by the controller, not outputs.
	if (kind == 2 && !FS_TASBackingName(physical) && Q_strcasecmp(COM_GetFileExtension(physical,NULL),".bsp")) return true;
	if (fstat(fd,&opened) || stat(physical,&named) || !S_ISREG(opened.st_mode) || opened.st_nlink != 1 ||
		opened.st_dev != named.st_dev || opened.st_ino != named.st_ino || opened.st_size < 0)
	{
		FS_TASPolicyLatchPath("input_identity",name);
		return false;
	}
	memset(&input,0,sizeof(input));
	Q_strncpyz(input.physical,physical,sizeof(input.physical));
	input.kind = kind;
	input.device = opened.st_dev;
	input.inode = opened.st_ino;
	input.links = opened.st_nlink;
	input.size = opened.st_size;
	input.mtime = opened.st_mtim.tv_sec;
	input.mtime_ns = opened.st_mtim.tv_nsec;
	input.ctime = opened.st_ctim.tv_sec;
	input.ctime_ns = opened.st_ctim.tv_nsec;
	Sys_LockMutex(fs_tas_policy_mutex);
	for (i = 0; i < fs_tas_inputcount; i++)
		if (!strcmp(fs_tas_inputs[i].physical,physical)) break;
	if (i == FS_TAS_INPUT_FILES) error = "input_bound";
	else if (i < fs_tas_inputcount)
	{
		if (memcmp(&input,&fs_tas_inputs[i],sizeof(input))) error = "input_changed";
	}
	else fs_tas_inputs[fs_tas_inputcount++] = input;
	Sys_UnlockMutex(fs_tas_policy_mutex);
	if (error) { FS_TASPolicyLatchPath(error,name); return false; }
	return true;
refused:
	FS_TASPolicyLatchPath("policy_physical",name);
	return false;
#else
	return true;
#endif
}
static const char *FS_TASDumpInputs(void)
{
#ifdef __linux__
	fs_tas_input_t *copy;
	unsigned int i, count;
	char hex[MAX_OSPATH*2+1];
	qboolean changed;
	if (!fs_tas_policy_enabled) return NULL;
	copy = BZ_Malloc(sizeof(fs_tas_inputs));
	Sys_LockMutex(fs_tas_policy_mutex);
	count = fs_tas_inputcount;
	memcpy(copy,fs_tas_inputs,count*sizeof(*copy));
	Sys_UnlockMutex(fs_tas_policy_mutex);
	// Logging can itself open files. Never print while holding the input mutex.
	for (i = 0; i < count; i++)
	{
		if (!FS_TASLookupHex(copy[i].physical,hex,sizeof(hex))) { BZ_Free(copy); return "input_encoding"; }
		Con_Printf("TASVFSINPUT 1 file %u %u %"PRIu64" %"PRIu64" %"PRIu64" %"PRIu64" %"PRId64" %u %"PRId64" %u %s\n",
			i+1,copy[i].kind,copy[i].device,copy[i].inode,copy[i].links,copy[i].size,
			copy[i].mtime,copy[i].mtime_ns,copy[i].ctime,copy[i].ctime_ns,hex);
	}
	BZ_Free(copy);
	Sys_LockMutex(fs_tas_policy_mutex);
	changed = count != fs_tas_inputcount;
	Sys_UnlockMutex(fs_tas_policy_mutex);
	if (changed) return "inputs_changed";
	Con_Printf("TASVFSINPUT 1 end %u\n",count);
#endif
	return FS_TASPolicyError();
}
static unsigned int FS_TASParentPolicy(searchpath_t *parent)
{
	return parent && parent->origin_policy_bound ? (parent->origin_policy_private?3:1) : 0;
}
static void FS_TASPolicyConstructor(searchpath_t *path, unsigned int parentpolicy)
{
	unsigned int kind, rootkind;
	path->origin_policy_bound = path->origin_policy_private = false;
	FS_TASPolicyInit();
	if (!fs_tas_policy_enabled || FS_TASPolicyError()) return;
#ifdef __linux__
	if (FS_TASDirectoryBacking(path->handle,path->origin_root,sizeof(path->origin_root)))
		path->origin_kind = FSORIGIN_DIRECTORY;
#endif
	switch (path->origin_kind)
	{
	case FSORIGIN_DIRECTORY:
		kind = FS_TASPhysicalClass(*path->origin_root ? path->origin_root : path->origin_name);
		if (kind != 1 && kind != 2) break;
		path->origin_policy_bound = true;
		path->origin_policy_private = (kind == 2);
		return;
	case FSORIGIN_OSFILE:
		kind = FS_TASPhysicalClass(path->origin_name);
		if (!kind) break;
		// A temporary native parent (split VPKs) is an input directory too.
		rootkind = *path->origin_root ? FS_TASPhysicalClass(path->origin_root) : 1;
		if (rootkind != 1 && rootkind != 2) break;
		path->origin_policy_bound = true;
		path->origin_policy_private = (kind == 2);
		return;
	case FSORIGIN_MEMBER:
		if (!path->origin_parent_id || !(parentpolicy & 1)) break;
		path->origin_policy_bound = true;
		path->origin_policy_private = (parentpolicy & 2) != 0;
		return;
	case FSORIGIN_MAP:
		if (!fs_tas_policy_began || strcmp(path->origin_name, fs_tas_worldfile)) break;
		path->origin_policy_bound = true;
		return;
	default:
		break;
	}
	FS_TASPolicyLatch("policy_origin");
}
static void FS_TASBegin_f(void)
{
	const char *error;
	if (Cmd_IsInsecure() || Cmd_FromGamecode()) { Con_Printf("TASVFSPOLICY 1 error untrusted\n"); return; }
	error = FS_TASPolicyError();
	if (!fs_tas_policy_enabled || Cmd_Argc() != 1) error = "policy_disabled";
	if (error) { Con_Printf("TASVFSPOLICY 1 error %s\n", error); FS_TASPolicyDetail(); return; }
	fs_tas_policy_began = true;
	Con_Printf("TASVFSPOLICY 1 begin component\n");
}
static void FS_TASLookup_f(void)
{
	static unsigned int serial;
	searchpath_t *paths[FS_TAS_LOOKUP_PATHS], *path;
	qboolean pureseen[FS_TAS_LOOKUP_PATHS] = {false};
	unsigned int count = 0, i, j, id, parentid, purecount = 0, epoch;
	flocation_t loc;
	vfsfile_t *file = NULL;
	hashfunc_t *hash = &hash_sha2_256;
	qbyte ctx[512], bytes[8192], digest[32];
	char hex[MAX_OSPATH*2+1], namehex[MAX_OSPATH*2+1], sha[65];
	const char *name, *error = NULL;
	qofs_t size = 0, total = 0;
	int got, want;

	if (Cmd_IsInsecure() || Cmd_FromGamecode())
	{
		Con_Printf("TASVFSLOOKUP 1 error untrusted\n");
		return;
	}
	if (!COM_CheckParm("-tas-vfs-probe"))
	{
		Con_Printf("TASVFSLOOKUP 1 error disabled\n");
		return;
	}
	if (Cmd_Argc() != 2 || !FS_TASLookupName(Cmd_Argv(1)))
	{
		Con_Printf("TASVFSLOOKUP 1 error logical_name\n");
		return;
	}
	name = Cmd_Argv(1);
	if (!FS_TASLookupHex(name, namehex, sizeof(namehex)) || hash->contextsize > sizeof(ctx) || hash->digestsize != sizeof(digest))
	{
		Con_Printf("TASVFSLOOKUP 1 error capacity\n");
		return;
	}

	error = FS_TASPolicyError();
	if (error) { Con_Printf("TASVFSLOOKUP 1 error %s\n", error); FS_TASPolicyDetail(); return; }
	COM_WorkerLock();
	epoch = fs_restarts;
	for (path = com_searchpaths; path; path = path->next)
	{
		if (count == countof(paths) || FS_TASLookupPathId(path, paths, count))
		{
			error = "path_bound";
			goto done;
		}
		if (!path->origin_id) { error = "origin_id_exhausted"; goto done; }
		paths[count++] = path;
	}
	if (!count)
	{
		error = "no_paths";
		goto done;
	}
	if (!++serial) ++serial;
	Con_Printf("TASVFSLOOKUP 1 begin %u %u %u %i %i %i component\n", serial, epoch, count, fs_puremode, com_fs_cache.ival, fs_mapmaterials.ival);
	if (!FS_TASLookupHex(fs_preferhint, hex, sizeof(hex)))
	{
		error = "path_encoding";
		goto done;
	}
	Con_Printf("TASVFSLOOKUP 1 prefer %s\n", hex);
	for (i = 0; i < count; i++)
	{
		path = paths[i];
		if (!FS_TASLookupHex(path->logicalpath, hex, sizeof(hex))) { error = "path_encoding"; goto done; }
		Con_Printf("TASVFSLOOKUP 1 path %u %u %s\n", i+1, path->flags, hex);
		if (!FS_TASLookupHex(path->purepath, hex, sizeof(hex))) { error = "path_encoding"; goto done; }
		Con_Printf("TASVFSLOOKUP 1 pure %u %s\n", i+1, hex);
		if (!FS_TASLookupHex(path->prefix, hex, sizeof(hex))) { error = "path_encoding"; goto done; }
		Con_Printf("TASVFSLOOKUP 1 prefix %u %s\n", i+1, hex);
		parentid = 0;
		for (j = 0; j < count; j++)
			if (path->origin_parent_id && paths[j]->origin_id == path->origin_parent_id)
			{
				if (parentid) { parentid = 0; break; } // ambiguous is not bound
				parentid = j+1;
			}
		if (!FS_TASLookupHex(path->origin_name, hex, sizeof(hex))) { error = "origin_encoding"; goto done; }
		Con_Printf("TASVFSLOOKUP 1 origin %u %u %u %s\n", i+1, (unsigned int)path->origin_kind, parentid, hex);
		if (!FS_TASLookupHex(path->origin_root, hex, sizeof(hex))) { error = "origin_encoding"; goto done; }
		Con_Printf("TASVFSLOOKUP 1 originroot %u %s\n", i+1, hex);
		Con_Printf("TASVFSLOOKUP 1 bound %u %u %u\n", i+1, path->origin_policy_bound, path->origin_policy_private);
	}
	for (path = com_purepaths; path; path = path->nextpure)
	{
		id = FS_TASLookupPathId(path, paths, count);
		if (!id || purecount == count || pureseen[id-1]) { error = "pure_bound"; goto done; }
		pureseen[id-1] = true;
		Con_Printf("TASVFSLOOKUP 1 pureorder %u %u\n", ++purecount, id);
	}
	id = 0;
	Q_strncpyz(sha, "-", sizeof(sha));
	if (FS_FLocateFile(name, FSLF_UNCACHED|FSLF_DONTREFERENCE|FSLF_QUIET, &loc))
	{
		id = FS_TASLookupPathId(loc.search, paths, count);
		if (!id) { error = "external_provider"; goto done; }
		file = FS_OpenReadLocationRaw(name, &loc);
		if (!file) { error = "open"; goto done; }
		size = VFS_GETLEN(file);
		if (size == qofs_ErrorValue() || size > ((qofs_t)1<<30)) { error = "file_bound"; goto done; }
		hash->init(ctx);
		while (total < size)
		{
			want = (size-total > sizeof(bytes)) ? sizeof(bytes) : (int)(size-total);
			got = VFS_READ(file, bytes, want);
			if (got <= 0 || got > want) { error = "read"; goto done; }
			hash->process(ctx, bytes, got);
			total += got;
		}
		if (VFS_READ(file, bytes, 1) != 0 || VFS_GETLEN(file) != size) { error = "read_changed"; goto done; }
		if (!VFS_CLOSE(file)) { file = NULL; error = "close"; goto done; }
		file = NULL;
		hash->terminate(digest, ctx);
		Base16_EncodeBlock(digest, sizeof(digest), sha, sizeof(sha));
		sha[sizeof(digest)*2] = 0;
	}
	for (path = com_searchpaths, i = 0; path && i < count; path = path->next, i++)
		if (path != paths[i]) { error = "graph_changed"; goto done; }
	if (path || i != count || fs_restarts != epoch) { error = "graph_changed"; goto done; }
	error = FS_TASPolicyError();
	if (error) goto done;
	Con_Printf("TASVFSLOOKUP 1 file %u %"PRIuQOFS" %s %s\n", id, size, sha, namehex);
	error = FS_TASDumpInputs();
	if (error) goto done;
	Con_Printf("TASVFSLOOKUP 1 end %u %u %u\n", serial, epoch, purecount);
done:
	if (file) VFS_CLOSE(file);
	if (FS_TASPolicyError()) error = FS_TASPolicyError();
	if (error) { Con_Printf("TASVFSLOOKUP 1 error %s\n", error); FS_TASPolicyDetail(); }
	COM_WorkerUnlock();
}

static int FS_FLocateFilePurpose(const char *filename, unsigned int lflags, flocation_t *loc, qboolean readonly_asset);
static vfsfile_t *FS_OpenReadLocationInternal(const char *fname, flocation_t *location, qboolean raw, qboolean readonly_asset);
#include "fs_tas_export.inc"

static void COM_CalcHash_Thread(void *ctx, void *fname, size_t a, size_t b)
{
	int h;
	struct
	{
		const char *name;
		hashfunc_t *hash;
		void *ctx;
	} hashes[] =
	{
//		{"crc16", &hash_crc16},
//		{"md4", &hash_md4},
#if defined(HAVE_SERVER) || defined(HAVE_CLIENT)
		{"md5", &hash_md5},
#endif
		{"sha1", &hash_sha1},
#if defined(HAVE_SERVER) || defined(HAVE_CLIENT)
//		{"sha224", &hash_sha2_224},
		{"sha256", &hash_sha2_256},
//		{"sha384", &hash_sha2_384},
//		{"sha512", &hash_sha2_512},
#endif
		//quakers: unconditional -- the updater has to verify manifest hashes on the
		//dedicated server too, and `fs_hash` is how we prove the engine agrees with
		//publish.py and the rust launcher on any given file.
		{"blake2b-256", &hash_blake2b_256},
	};
	qbyte digest[DIGEST_MAXSIZE];
	qbyte digesttext[DIGEST_MAXSIZE*2+1];
	qbyte block[65536];
	int csize;
	quint64_t fsize = 0;
	quint64_t tsize = 0;
	unsigned int pct, opct=~0;
	vfsfile_t *f = FS_OpenVFS(fname, "rb", FS_GAME);

	if (f)
	{
		tsize = VFS_GETLEN(f);
		Con_Printf("%s: Processing...\r", (char*)fname);

		for (h = 0; h < countof(hashes); h++)
		{
			hashes[h].ctx = Z_Malloc(hashes[h].hash->contextsize);
			hashes[h].hash->init(hashes[h].ctx);
		}

		for(;;)
		{
			csize = VFS_READ(f, block, sizeof(block));
			if (csize <= 0)
				break;
			fsize += csize;
			for (h = 0; h < countof(hashes); h++)
			{
				hashes[h].hash->process(hashes[h].ctx, block, csize);
			}
			pct = (100*fsize)/tsize;
			if (pct != opct)
			{
				Con_Printf("%s: %i%%...\r", (char*)fname, pct);
				opct = pct;
			}
		}

		VFS_CLOSE(f);

		Con_Printf("%s: %s\n", (char*)fname, FS_AbbreviateSize(block,sizeof(block), fsize));
		for (h = 0; h < countof(hashes); h++)
		{
			hashes[h].hash->terminate(digest, hashes[h].ctx);
			Z_Free(hashes[h].ctx);

			digesttext[Base16_EncodeBlock(digest, hashes[h].hash->digestsize, digesttext, sizeof(digesttext)-1)] = 0;
			Con_Printf("  %s: %s\n", hashes[h].name, digesttext);
		}
	}
	Z_Free(fname);
}
static void COM_CalcHash_f(void)
{
	if (Cmd_IsInsecure())
		return;	//the local user's own command
	if (Cmd_Argc() != 2)
		Con_Printf("%s <FILENAME>: computes various hashes of the specified file\n", Cmd_Argv(0));
	else
		COM_AddWork(WG_LOADER, COM_CalcHash_Thread, NULL, Z_StrDup(Cmd_Argv(1)), 0, 0);
}

/*
============
COM_WriteFile

The filename will be prefixed by the current game directory
============
*/
qboolean COM_WriteFile (const char *filename, enum fs_relative fsroot, const void *data, int len)
{
	qboolean success = false;
	vfsfile_t *vfs;

	Sys_Printf ("COM_WriteFile: %s\n", filename);

	FS_CreatePath(filename, fsroot);
	vfs = FS_OpenVFS(filename, "wb", fsroot);
	if (vfs)
	{
		success = VFS_WRITE(vfs, data, len) == len;	//FTESurf Patch 1116: a short write (disk full) is a failure
		success = VFS_CLOSE(vfs) && success;

		if (fsroot >= FS_GAME)
			FS_FlushFSHashWritten(filename);
		//else FS_OpenVFS told the table itself (FS_FlushFSHashSystem)
	}
	return success;
}

/*
============
COM_CreatePath

Only used for CopyFile and download
============
*/
static void	COM_CreatePath (char *path)
{
	char	*ofs;

	if (!FS_TASCheckOSOpen(path,"wb")) return;
	if (fs_readonly)
		return;

	for (ofs = path+1 ; *ofs ; ofs++)
	{
		if (*ofs == '/')
		{	// create the directory
			*ofs = 0;
			Sys_mkdir (path);
			*ofs = '/';
		}
	}
}


/*
===========
COM_CopyFile

Copies a file over from the net to the local cache, creating any directories
needed.  This is for the convenience of developers using ISDN from home.
===========
*/
/*
static void COM_CopyFile (char *netpath, char *cachepath)
{
	FILE	*in, *out;
	int		remaining, count;
	char	buf[4096];

	remaining = COM_FileOpenRead (netpath, &in);
	COM_CreatePath (cachepath);	// create directories up to the cache file
	out = fopen(cachepath, "wb");
	if (!out)
		Sys_Error ("Error opening %s", cachepath);

	while (remaining)
	{
		if (remaining < sizeof(buf))
			count = remaining;
		else
			count = sizeof(buf);
		fread (buf, 1, count, in);
		fwrite (buf, 1, count, out);
		remaining -= count;
	}

	fclose (in);
	fclose (out);
}
//*/

int fs_hash_dups;
int fs_hash_files;

//normally the filesystem drivers pass a pre-allocated bucket and static strings to us
//the OS driver can't really be expected to track things that reliably however, so it just gives names via the stack.
//these files are grouped up to avoid excessive memory allocations.
struct fsbucketblock
{
	struct fsbucketblock *prev;
	int used;
	int total;
	qbyte data[1];
};
static struct fsbucketblock *fs_hash_filebuckets;
//P1838: fixed 2MiB ceiling on 64-bit; also sizes the very first rebuild.
#define FS_HASH_BUCKETS 262144u
static unsigned int fs_hash_rebuilds;
static double fs_hash_rebuild_seconds;
static qboolean fs_hash_rebuilding;	//Patch 388: FS_RebuildFSHash is filling a freshly flushed table

static void FS_FlushFSHashReally(qboolean domutexes)
{
	COM_AssertMainThread("FS_FlushFSHashReally");
	if (!domutexes || Sys_LockMutex(fs_thread_mutex))
	{
		com_fschanged = true;

		if (filesystemhash.numbuckets)
		{
			int i;
			for (i = 0; i < filesystemhash.numbuckets; i++)
				filesystemhash.bucket[i] = NULL;
		}

		while (fs_hash_filebuckets)
		{
			struct fsbucketblock *n = fs_hash_filebuckets->prev;
			Z_Free(fs_hash_filebuckets);
			fs_hash_filebuckets = n;
		}

		if (domutexes)
			Sys_UnlockMutex(fs_thread_mutex);
	}
}

//FTESurf Patch 889: Momentum's mount/<game>_placeholder.vpk stand-ins and the filtered HL2 visual
//fallback stay below ordinary mounts. Their hash depth is offset so a later pack (such as a map's
//own pakfile) can be inserted incrementally above them instead of leaving the hash stale.
#define FS_STANDIN_DEPTH 0x100000
#define SPF_HL2_VISUAL 16384u // Local to this file: only the filtered HL2 fallback mounts carry it.
static qboolean FS_IsStandInPack(const char *logicalpath, unsigned int flags)
{
	size_t l = strlen(logicalpath), s = strlen("_placeholder.vpk");
	return (flags & SPF_HL2_VISUAL) || ((flags & SPF_ADDON) && !(flags & SPF_ISDIR) && l > s && !Q_strcasecmp(logicalpath + l - s, "_placeholder.vpk"));
}
static int FS_HashDepth(const searchpath_t *sp, int depth)
{
	return FS_IsStandInPack(sp->logicalpath, sp->flags) ? FS_STANDIN_DEPTH + depth : depth;
}

/*FTESurf Patch 2748: the name table's own hash and links.  A rebuild files 360,000 names on Lex's PC, and hashed each of
  them a byte at a time, 185 ms a map.  A name is hashed eight bytes at a time (|0x20 is a coarser fold than the compare's,
  so equal names get equal hashes), and a packed file's bucket keeps its hash, so the next rebuild does not read its name.
  The lowest two bits are flags.  Nothing outside this file walks the table.*/
#define FSHB_KNOWN 1u	//0 is a bucket never filed
#define FSHB_OTHER 2u	//another copy of this name was seen, here or deeper: see FS_RebuildFSHash_Update
#define FS_HASHSLOT(h) (((h)>>2) & (FS_HASH_BUCKETS-1))
static unsigned int FS_HashName(const char *name, size_t len)
{
	quint64_t h = len, v;
	for (; len >= 8; name += 8, len -= 8)
	{
		memcpy(&v, name, 8);
		h = (h ^ (v | 0x2020202020202020ull)) * 0x9e3779b97f4a7c15ull;
		h ^= h>>32;
	}
	if (len)
	{
		v = 0;
		memcpy(&v, name, len);
		h = (h ^ (v | 0x2020202020202020ull)) * 0x9e3779b97f4a7c15ull;
		h ^= h>>32;
	}
	h *= 0x9e3779b97f4a7c15ull;
	return ((unsigned int)(h>>32) & ~FSHB_OTHER) | FSHB_KNOWN;
}
static fsbucket_t *FS_HashFind(const char *name, unsigned int h)
{
	bucket_t *b;
	for (b = filesystemhash.bucket[FS_HASHSLOT(h)]; b; b = b->next)
	{
		if (!((((fsbucket_t*)b)->hash ^ h) & ~FSHB_OTHER) && !Q_strcasecmp(name, b->key.string))
			return (fsbucket_t*)b;
	}
	return NULL;
}
//A loader thread may be walking the chain: a bucket is whole before it is linked, and one that is unlinked keeps its next.
static void FS_HashLink(fsbucket_t *f, const char *name, void *data, unsigned int h)
{
	bucket_t **slot = &filesystemhash.bucket[FS_HASHSLOT(h)];
	f->hash = h;
	f->buck.key.string = name;
	f->buck.data = data;
	f->buck.next = *slot;
#ifdef __GNUC__
	__atomic_store_n(slot, &f->buck, __ATOMIC_RELEASE);
#else
	*slot = &f->buck;
#endif
}
static void FS_HashUnlink(fsbucket_t *f)
{
	bucket_t **link;
	for (link = &filesystemhash.bucket[FS_HASHSLOT(f->hash)]; *link; link = &(*link)->next)
	{
		if (*link == &f->buck)
		{
			*link = f->buck.next;
			return;
		}
	}
}

/*FTESurf Patch 2748: which folders a package holds files in.  The scripts list "data/saves/..." and the like some eighty
  ways, and each listing matched its pattern against every name of every mounted pack: 2 to 4 ms.  Every folder above every
  name sets two bits; a pattern whose fixed folders ("data/saves/x/" of "data/saves/x/save*") are not among them cannot match
  a name in there.  A package never changes, so this is made once, when it is first filed.*/
static searchpath_t *fs_hash_dirsof;	//the package now being filed, while its folders are not known
static size_t fs_hash_dirslen;	//FS_NoteDirs: how long the last name's folder was
//a real folder, whose files come and go: only these can make a file.
#define FS_ISFOLDER(sp) (((sp)->flags & SPF_ISDIR) || (sp)->handle->CreateFile)
static unsigned int FS_DirBits(const char *name, size_t len, unsigned int *second)
{
	unsigned int h = FS_HashName(name, len)>>2;
	*second = (h>>13) & (countof(fs_hash_dirsof->dirs)*32-1);
	return h & (countof(fs_hash_dirsof->dirs)*32-1);
}
static void FS_NoteDirs(searchpath_t *sp, const char *fname)
{
	static char last[MAX_OSPATH];	//names come folder by folder
	const char *sl = strrchr(fname, '/');
	size_t len = sl ? sl - fname : 0;
	unsigned int a, b;
	if (strchr(fname, '\\'))
	{	//wildcmp takes it for a slash: this path stays unfiltered
		fs_hash_dirsof = NULL;
		return;
	}
	if (!len || (len == fs_hash_dirslen && !memcmp(last, fname, len)))
		return;
	if (len < sizeof(last))
	{
		memcpy(last, fname, len);
		fs_hash_dirslen = len;
	}
	for (; len; len--)
	{
		if (fname[len] != '/')
			continue;
		a = FS_DirBits(fname, len, &b);
		if ((sp->dirs[a>>5] & (1u<<(a&31))) && (sp->dirs[b>>5] & (1u<<(b&31))))
			continue;
		sp->dirs[a>>5] |= 1u<<(a&31);
		sp->dirs[b>>5] |= 1u<<(b&31);
	}
}
//false: no name in this path can match the pattern.
static qboolean FS_MayHold(const searchpath_t *sp, const char *match)
{
	unsigned int a, b;
	size_t len;
	if (!sp || !sp->dirsknown || !match || strchr(match, '\\'))
		return true;
	len = strcspn(match, "*?");
	while (len && match[len] != '/')
		len--;
	if (!len)
		return true;
	a = FS_DirBits(match, len, &b);
	return (sp->dirs[a>>5] & (1u<<(a&31))) && (sp->dirs[b>>5] & (1u<<(b&31)));
}
//files a path's names, and notes a package's folders the first time.
static void QDECL FS_AddFileHash(int depth, const char *fname, fsbucket_t *filehandle, void *pathhandle);
static void FS_HashPath(searchpath_t *search, int depth)
{
	fs_hash_dirslen = 0;
	if (!search->dirsknown && !FS_ISFOLDER(search))
		fs_hash_dirsof = search;
	search->handle->BuildHash(search->handle, depth, FS_AddFileHash);
	if (fs_hash_dirsof)
	{
		search->dirsknown = true;
		fs_hash_dirsof = NULL;
	}
}

static void FS_RebuildFSHash_Update(const char *fname);
static void FS_HashFromThread(void *ctx, void *data, size_t a, size_t b)
{
	FS_RebuildFSHash_Update(data);
	Z_Free(data);
}
static void QDECL FS_AddFileHash(int depth, const char *fname, fsbucket_t *filehandle, void *pathhandle)
{
	fsbucket_t *old;
	unsigned int h;

	if (!filehandle && !Sys_IsMainThread())
	{	//Patch 2748: a loader thread made a file (a Vulkan screenshot): the main thread may be changing the table right now
		COM_AddWork(WG_MAIN, FS_HashFromThread, NULL, Z_StrDup(fname), 0, 0);
		return;
	}
	if (fs_hash_dirsof)
		FS_NoteDirs(fs_hash_dirsof, fname);

	//Patch 388: drivers keep this pointer and call it from OpenVFS (fs_stdio.c:282 on every
	//write or append, i.e. every log line on Linux).  P196: while com_fschanged is set the table
	//may still link a freed searchpath's buckets; the next rebuild indexes the file anyway.
	if (com_fschanged && !fs_hash_rebuilding)
		return;
	h = (filehandle && filehandle->hash) ? (filehandle->hash & ~FSHB_OTHER) : FS_HashName(fname, strlen(fname));
	old = FS_HashFind(fname, h);

	if (old)
	{
		fs_hash_dups++;
		if (depth >= old->depth)
		{
			old->hash |= FSHB_OTHER;
			return;
		}

		FS_HashUnlink(old);
		h |= FSHB_OTHER;
	}

	if (!filehandle)
	{
		int nlen = strlen(fname)+1;
		int plen = sizeof(*filehandle)+nlen;
		plen = (plen+fte_alignof(fsbucket_t)-1) & ~(fte_alignof(fsbucket_t)-1);
		if (!fs_hash_filebuckets || fs_hash_filebuckets->used+plen > fs_hash_filebuckets->total)
		{
			void *o = fs_hash_filebuckets;
			fs_hash_filebuckets = Z_Malloc(65536);
			fs_hash_filebuckets->total = 65536 - sizeof(*fs_hash_filebuckets);
			fs_hash_filebuckets->prev = o;
		}
		filehandle = (fsbucket_t*)(fs_hash_filebuckets->data+fs_hash_filebuckets->used);
		fs_hash_filebuckets->used += plen;

		if (!filehandle)
			return;	//eep!
		memcpy((char*)(filehandle+1), fname, nlen);
		fname = (char*)(filehandle+1);
	}
	filehandle->depth = depth;

	FS_HashLink(filehandle, fname, pathhandle, h);
	fs_hash_files++;
}

#ifndef FTE_TARGET_WEB
static void FS_RebuildFSHash(qboolean domutex)
{
	int depth = 1;
	double started;
	searchpath_t	*search;
	if (!com_fschanged)
		return;

	COM_AssertMainThread("FS_RebuildFSHash");
	if (domutex && !Sys_LockMutex(fs_thread_mutex))
		return;	//amg!

	started = Sys_DoubleTime();
	if (com_fsneedreload)
		FS_ReloadPackFilesFlags(~0);

	if (!filesystemhash.numbuckets)
	{
		filesystemhash.numbuckets = FS_HASH_BUCKETS;
		filesystemhash.bucket = (bucket_t**)Z_Malloc(Hash_BytesForBuckets(filesystemhash.numbuckets));
	}
	else
	{
		FS_FlushFSHashReally(false);
	}
	Hash_InitTable(&filesystemhash, filesystemhash.numbuckets, filesystemhash.bucket);

	fs_hash_dups = 0;
	fs_hash_files = 0;

	fs_hash_rebuilding = true;
	if (com_purepaths)
	{	//go for the pure paths first.
		for (search = com_purepaths; search; search = search->nextpure)
		{
			FS_HashPath(search, depth++);
		}
	}
	if (fs_puremode < 2)
	{
		for (search = com_searchpaths ; search ; search = search->next)
		{
			FS_HashPath(search, FS_HashDepth(search, depth));
			depth++;
		}
	}
	fs_hash_rebuilding = false;

	com_fschanged = false;
	com_fsneedreload = false;
	fs_listgen++;	//also where an external change found by PollChanges lands
	fs_hash_rebuilds++;
	fs_hash_rebuild_seconds += Sys_DoubleTime() - started;

	if (domutex)
		Sys_UnlockMutex(fs_thread_mutex);

	Con_DPrintf("%i unique files, %i duplicates\n", fs_hash_files, fs_hash_dups);
}
#endif

//is this the handle of a mounted folder (what a loose file's bucket points at)?
static qboolean FS_IsFolder(const void *handle)
{
	searchpath_t *search;
	for (search = com_searchpaths; search; search = search->next)
		if (search->handle == handle && FS_ISFOLDER(search))
			return true;
	return false;
}
/*FTESurf Patch 2748: one file appeared or went away.  Every path was asked for the name, first to last, and a package
  answers by comparing it with each of its own: a file removed or renamed away is in none of them, so a save's temporary name
  cost 4 ms, three times a save.  A package cannot have changed: only folders are asked, unless the table saw another copy of
  this name (FSHB_OTHER), which one of the packages may hold.  Depths count from 1, as in FS_RebuildFSHash.
  The loader's threads are not stopped any more (COM_WorkerLock ended all four and started them again): see FS_HashLink.*/
static void FS_RebuildFSHash_Update(const char *fname)
{
	flocation_t loc;
	searchpath_t *search;
	int depth = 1;
	fsbucket_t *old;
	void *filehandle = NULL;
	unsigned int h;
	qboolean all, packed;

	if (!Sys_IsMainThread())
	{
		COM_AddWork(WG_MAIN, FS_HashFromThread, NULL, Z_StrDup(fname), 0, 0);
		return;
	}
	//before the stale return, so a map landing while stale still counts. maps/ only: QC
	//fclose comes through here for every data file it writes (pr_bgcmd.c)
	if (!Q_strncasecmp(fname, "maps/", 5))
		fs_listgen++;
	if (com_fschanged)
		return;

	h = FS_HashName(fname, strlen(fname));
	old = FS_HashFind(fname, h);
	all = old && (old->hash & FSHB_OTHER);
	packed = old && !FS_IsFolder(old->buck.data);

	if (!filehandle && com_purepaths)
	{	//go for the pure paths first.
		for (search = com_purepaths; search; search = search->nextpure)
		{
			if ((all || FS_ISFOLDER(search)) && search->handle->FindFile(search->handle, &loc, fname, NULL))
			{
				filehandle = loc.fhandle;
				break;
			}
			depth++;
		}
	}
	if (!filehandle && fs_puremode < 2)
	{
		for (search = com_searchpaths ; search ; search = search->next)
		{
			if ((all || FS_ISFOLDER(search)) && search->handle->FindFile(search->handle, &loc, fname, NULL))
			{
				filehandle = loc.fhandle;
				depth = FS_HashDepth(search, depth);	//P889
				break;
			}
			depth++;
		}
	}
	if (packed && !all && (!filehandle || old->depth <= depth))
	{	//a package's copy, still the first
		if (filehandle)
			old->hash |= FSHB_OTHER;
		return;
	}
	if (old && !packed && filehandle == old->buck.data && depth == old->depth && !strcmp(fname, old->buck.key.string))
		return;	//written again

	if (!Sys_LockMutex(fs_thread_mutex))
		return;	//amg!

	if (old)
	{
		FS_HashUnlink(old);
		fs_hash_files--;
	}

	if (filehandle)
	{
		FS_AddFileHash(depth, fname, NULL, filehandle);
		if ((packed || all) && (old = FS_HashFind(fname, h)))
			old->hash |= FSHB_OTHER;
	}

	Sys_UnlockMutex(fs_thread_mutex);
}

#ifdef _WIN32
#define FS_ISSLASH(c) ((c) == '/' || (c) == '\\')
#define FS_FOLD(c) ((c) >= 'A' && (c) <= 'Z' ? (c) - 'A' + 'a' : (c))
#else
#define FS_ISSLASH(c) ((c) == '/')
#endif
//what follows the folder in name, or NULL when it is not in there.
static const char *FS_WithinFolder(const char *folder, const char *name)
{
	size_t len = strlen(folder);
	while (len && FS_ISSLASH(folder[len-1]))
		len--;
	if (!len || strlen(name) <= len || !FS_ISSLASH(name[len]))
		return NULL;
#ifdef _WIN32
	{
		size_t i;
		for (i = 0; i < len; i++)
			if (FS_FOLD(folder[i]) != FS_FOLD(name[i]) && !(FS_ISSLASH(folder[i]) && FS_ISSLASH(name[i])))
				return NULL;
	}
#else
	if (memcmp(folder, name, len))
		return NULL;
#endif
	for (name += len; FS_ISSLASH(*name); name++)
		;
	return name;
}
static void FS_HashSystemFromThread(void *ctx, void *data, size_t a, size_t b)
{
	FS_FlushFSHashSystem(data);
	Z_Free(data);
}
/*FTESurf Patch 2748: a file was made by its system path (the settings of a first start: a key, a certificate; a download).
  That marked the whole table out of date, and until the next map every lookup asked every path in turn: 10 ms a sound, model
  or picture not yet loaded, 190 ms for the noclip ghost.  A file in the game's own folder and in none of the mounted ones
  changes nothing; one in a mounted folder changes its own name.  Anything else is as before.*/
void FS_FlushFSHashSystem(const char *osname)
{
	searchpath_t *search;
	const char *rel;
	char name[MAX_OSPATH];
	int i;

	if (!Sys_IsMainThread())
	{	//FTESurf Patch 2924: vulkan.pcache, written on a thread after a map load (P2930), left the table out of date for the whole map: 3.5 ms a lookup
		COM_AddWork(WG_MAIN, FS_HashSystemFromThread, NULL, Z_StrDup(osname), 0, 0);
		return;
	}
	if (com_fschanged)
	{
		FS_FlushFSHashFull();
		return;
	}
	if (!(*com_gamepath && FS_WithinFolder(com_gamepath, osname)) && !(com_homepathenabled && *com_homepath && FS_WithinFolder(com_homepath, osname)))
	{
		FS_FlushFSHashFull();
		return;
	}
	for (search = com_searchpaths; search; search = search->next)
	{
		if (!FS_ISFOLDER(search) || !(rel = FS_WithinFolder(search->logicalpath, osname)) || !*rel)
			continue;
		Q_strncpyz(name, rel, sizeof(name));
		for (i = 0; name[i]; i++)
			if (FS_ISSLASH(name[i]))
				name[i] = '/';
		FS_RebuildFSHash_Update(name);
	}
}
void FS_FlushFSHashWritten(const char *fname)
{
	FS_RebuildFSHash_Update(fname);
}
void FS_FlushFSHashRemoved(const char *fname)
{
	FS_RebuildFSHash_Update(fname);
}
void FS_FlushFSHashFull(void)
{	//any calls to this are typically a bug...
	//that said, figuring out if the file was actually within quake's filesystem isn't easy.
	com_fschanged = true;
	fs_listgen++;

	//for safety we would need to sync with all threads, so lets just not bother.
	//FS_FlushFSHashReally(true);

	//ftesurf (P196): which makes com_fschanged a stronger statement than "out of date".
	//The caller has usually just ClosePath'd and Z_Free'd a searchpath, and its buckets are
	//still linked in filesystemhash.  So while this flag is set, NOTHING may walk that table
	//-- not to read it and not to insert into it.  FS_FLocateFile and FS_RebuildFSHash_Update
	//already check; FS_AddPathHandle did not, and crashed on exit.  See FS_AddPathHandle.
}


/*
===========
COM_FindFile

Finds the file in the search path.
Sets com_filesize and one of handle or file
===========
*/
//if loc is valid, loc->search is always filled in, the others are filled on success.
//returns 0 if couldn't find.
// Match the complete family boundary, never a sibling prop (metal_box2).
// The render mesh UVs, skins and normal maps differ between the games.
static qboolean FS_IsPortalCubeFile(const char *filename)
{
	static const char model[] = "models/props/metal_box";
	static const char material[] = "materials/models/props/metal_box";
	if (!Q_strncasecmp(filename, model, sizeof(model)-1))
		return filename[sizeof(model)-1] == '.';
	if (!Q_strncasecmp(filename, material, sizeof(material)-1))
	{
		const char *suffix = filename + sizeof(material)-1;
		return (*suffix == '.' || *suffix == '_') && !strpbrk(suffix, "/\\");
	}
	return false;
}

static int FS_FLocateFilePurpose(const char *filename, unsigned int lflags, flocation_t *loc, qboolean readonly_asset)
{
	int depth=0;
	searchpath_t	*search;
	char cleanpath[MAX_OSPATH];
	flocation_t allownoloc;

	void *pf = NULL;
	unsigned int found = FF_NOTFOUND;
	const char *preferhint = fs_preferhint;
	qboolean knife_texture = false;
#ifndef SERVERONLY
	char legacyasset[MAX_OSPATH];
#endif

	if (!loc)
		loc = &allownoloc;

	loc->fhandle = NULL;
	loc->offset = 0;
	*loc->rawname = 0;
	loc->search = NULL;
	loc->len = -1;
	if (!FS_TASCheckName(filename)) goto fail;

	if (!strncmp(filename, "file:", 5))
	{
		if (fs_allowfileuri && Sys_ResolveFileURL(filename, strlen(filename), cleanpath, sizeof(cleanpath)))
		{
			fs_finds++;
			found = fs_allowfileuri->handle->FindFile(fs_allowfileuri->handle, loc, cleanpath, NULL);
			if (found)
				loc->search = fs_allowfileuri;
		}
		pf = NULL;
		goto fail;
	}

	filename = FS_GetCleanPath(filename, (lflags&FSLF_QUIET), cleanpath, sizeof(cleanpath));
	if (!filename)
	{
		pf = NULL;
		goto fail;
	}

#ifndef SERVERONLY
	// Scoped Legacy reads have disjoint cache names. They never use a loose
	// file, map pak, CSS model, or replacement if the installed stock VPK misses.
	{
		static const char matprefix[] = "materials/ftesurf/legacy/";
		static const char mdlprefix[] = "models/ftesurf/legacy/";
		static const char cssprefix[] = "models/ftesurf/css/";
		qboolean mat = !Q_strncasecmp(filename, matprefix, sizeof(matprefix)-1);
		qboolean css = !Q_strncasecmp(filename, cssprefix, sizeof(cssprefix)-1);
		if (mat || css || !Q_strncasecmp(filename, mdlprefix, sizeof(mdlprefix)-1))
		{
			const char *member = filename + (mat ? sizeof(matprefix)-1 : css ? sizeof(cssprefix)-1 : sizeof(mdlprefix)-1);
			const char *root = css ? fs_css_weapon_assets_path : fs_knife_assets_path;
			char package[MAX_OSPATH];
			if (!*root || fs_puremode >= 2)
				goto fail;
			if (mat)
			{
				if (Q_strcasecmp(COM_GetFileExtension(member, NULL), ".vtf") ||
				    (Q_strncasecmp(member, "customization/", 14) && Q_strncasecmp(member, "v_models/", 9)))
					goto fail;
				Q_snprintfz(legacyasset, sizeof(legacyasset), "materials/models/weapons/%s", member);
			}
			else
			{
				const char *ext;
				// P2412: mounted world props, not the first-person arm rigs.
				// Keep the retail pack, suffix and pure-mode checks below.
				if (css && !Q_strncasecmp(member, "w_knife_t.", 10)) ext = member + 9;
				else if (css && !Q_strncasecmp(member, "w_pist_usp.", 11)) ext = member + 10;
				else if (css && !Q_strncasecmp(member, "w_pist_usp_silencer.", sizeof("w_pist_usp_silencer"))) ext = member + sizeof("w_pist_usp_silencer") - 1;
				else if (css && !Q_strncasecmp(member, "w_pist_glock18.", 15)) ext = member + 14;
				else if (css && !Q_strncasecmp(member, "w_snip_scout.", 13)) ext = member + 12;
				else if (!css && !Q_strncasecmp(member, "w_knife.", 8)) ext = member + 7;
				else if (!css && !Q_strncasecmp(member, "v_pist_223.", 11)) ext = member + 10;
				else if (!css && !Q_strncasecmp(member, "v_snip_ssg08.", 13)) ext = member + 12;
				else if (!Q_strncasecmp(member, "v_pist_glock18.", 15)) ext = member + 14;
				else goto fail;
				if (Q_strcasecmp(ext, ".mdl") && Q_strcasecmp(ext, ".ani") &&
				    Q_strcasecmp(ext, ".dx90.vtx") && Q_strcasecmp(ext, ".vvd"))
					goto fail;
				Q_snprintfz(legacyasset, sizeof(legacyasset), "models/weapons/%s", member);
			}
			Q_snprintfz(package, sizeof(package), "%s/%s", root, css ? "cstrike_pak_dir.vpk" : "pak01_dir.vpk");
			for (search = com_searchpaths; search; search = search->next)
			{
				if ((search->flags & (SPF_TEMPORARY|SPF_UNTRUSTED)) || Q_strcasecmp(search->logicalpath, package))
					continue;
				fs_finds++;
				found = search->handle->FindFile(search->handle, loc, legacyasset, NULL);
				if (found == FF_FOUND)
				{
					loc->search = search;
					lflags |= FSLF_UNCACHED; // Never harvest an alias into the map cache.
					filename = legacyasset;
				}
				else found = FF_NOTFOUND;
				break;
			}
			goto fail;
		}
	}
	// Namespaced Portal assets keep the two Source models and materials apart.
	// Never consult map packs for these aliases. A prepared local addon can
	// still supply the original pg2 paths when the Steam pack isn't mounted.
	{
		const char *scope = strchr(filename, '/');
		if (scope && (!Q_strncasecmp(scope, "/ftesurf/pg1/", 13) || !Q_strncasecmp(scope, "/ftesurf/pg2/", 13)))
		{
			const char *member = scope + 13;
			static const char material[] = "models/weapons/v_models/v_portalgun/";
			static const char held[] = "models/weapons/w_models/portalgun/";
			const char *ext = COM_GetFileExtension(member, NULL);
			int game = scope[11] - '1';
			char asset[MAX_QPATH];
			*asset = 0;
			if (scope == filename + 6 && !Q_strncasecmp(filename, "models/", 7) &&
				(!Q_strncasecmp(member, "v_portalgun.", 12) || !Q_strncasecmp(member, "w_portalgun.", 12)) &&
				(!Q_strcasecmp(member + 11, ".mdl") || !Q_strcasecmp(member + 11, ".vvd") ||
				 !Q_strcasecmp(member + 11, ".dx90.vtx") || !Q_strcasecmp(member + 11, ".ani")))
				Q_snprintfz(asset, sizeof(asset), "models/weapons/%s", member);
			else if (scope == filename + 9 && !Q_strncasecmp(filename, "materials/", 10) &&
				(!Q_strncasecmp(member, material, sizeof(material)-1) || !Q_strncasecmp(member, held, sizeof(held)-1)) &&
				(!Q_strcasecmp(ext, ".vmt") || !Q_strcasecmp(ext, ".vtf")))
				Q_snprintfz(asset, sizeof(asset), "materials/%s", member);
			else if (game == 1 && scope == filename + 5 && !Q_strncasecmp(filename, "sound/", 6) &&
				(!Q_strcasecmp(member, "portalgun_shoot_blue1.wav") || !Q_strcasecmp(member, "portalgun_shoot_red1.wav") ||
				 !Q_strcasecmp(member, "portal_open1.wav") || !Q_strcasecmp(member, "portal_exit_01.wav") ||
				 !Q_strcasecmp(member, "portal_exit_02.wav")))
				Q_snprintfz(asset, sizeof(asset), "sound/weapons/portalgun/%s", member);
			if (*asset && *fs_portal_pack[game] && fs_puremode < 2)
				for (search = com_searchpaths; search; search = search->next)
				{
					if ((search->flags & (SPF_TEMPORARY|SPF_UNTRUSTED)) || Q_strcasecmp(search->logicalpath, fs_portal_pack[game]))
						continue;
					fs_finds++;
					if (search->handle->FindFile(search->handle, loc, asset, NULL) == FF_FOUND)
					{
						loc->search = search;
						found = FF_FOUND;
						lflags |= FSLF_UNCACHED;
						goto fail;
					}
					break;
				}
		}
	}
	// One fixed read-only alias: never let CSS's same-named diffuse win this lookup.
	if (!strcmp(filename, fs_knife_texture_alias))
	{
		if (!*fs_knife_assets_path)
			goto fail;
		filename = "materials/models/weapons/v_models/knife_t/knife_t.vtf";
		preferhint = fs_knife_assets_path;
		knife_texture = true;
	}
#endif

	if (com_fs_cache.ival && !com_fschanged && !(lflags & (FSLF_IGNOREPURE|FSLF_UNCACHED)) && !*preferhint)
	{	//nettest (P26 Part 2): a prefer-hint bypasses the cache fast-path -- the hash keeps only the highest-
		//priority hit per filename, which is exactly the copy the hint wants to OVERRIDE, so fall through to
		//the full search (pf = NULL) and let the preferred-searchpath pass below pick the hinted game's copy.
		fsbucket_t *b = FS_HashFind(filename, FS_HashName(filename, strlen(filename)));	//FTESurf Patch 2748
		if (b)
		{
			pf = b->buck.data;
			filename = b->buck.key.string;	//update the filename to use the correct file case...
		}
		else
			goto fail;
	}
	else
		pf = NULL;

	if (*preferhint && found == FF_NOTFOUND && ((lflags & FSLF_IGNOREPURE) || fs_puremode < 2))
	{	//nettest (P26 Part 2): load a SPECIFIC game's copy -- search ONLY searchpaths whose logicalpath
		//contains the hint (the resolved game dir), so e.g. CS:S cs_assault wins over the CS1.6 one.  On a
		//miss this leaves found==FF_NOTFOUND and the normal pure/main loops below run as the fallback.
		for (search = com_searchpaths ; search ; search = search->next)
		{
			if ((lflags & FSLF_SECUREONLY) && (search->flags & SPF_UNTRUSTED))
				continue;
			{	//match the hint at a PATH BOUNDARY so a game dir can't match a longer one that starts with it
				//(e.g. ".../Call of Duty" must NOT match ".../Call of Duty 2").  The hint is a full resolved
				//dir, so it matches at the start and must be followed by a separator or end-of-string.
				const char *m;
				if (knife_texture)
				{
					m = search->logicalpath;
					if (Q_strncasecmp(m, preferhint, strlen(preferhint)))
						continue;
				}
				else
				{
					m = Q_strcasestr(search->logicalpath, preferhint);
					if (!m)
						continue;
				}
				m += strlen(preferhint);
				if (*m && *m != '/' && *m != '\\')
					continue;
			}
			fs_finds++;
			found = search->handle->FindFile(search->handle, loc, filename, NULL);
			if (found)
			{
				if (!(lflags & FSLF_DONTREFERENCE))
				{
					if ((search->flags & fs_referencetype) != fs_referencetype)
						Con_DPrintf("%s became referenced due to %s\n", search->purepath, filename);
					search->flags |= fs_referencetype;
				}
				loc->search = search;
				break;
			}
		}
	}

	// A missing/private-pure-refused Legacy texture must never fall back to CSS.
	if (knife_texture)
		goto fail;

	if (com_purepaths && found == FF_NOTFOUND && !(lflags & FSLF_IGNOREPURE))
	{
		//check if its in one of the 'pure' packages. these override the default ones.
		for (search = com_purepaths ; search ; search = search->nextpure)
		{
			if ((lflags & FSLF_SECUREONLY) && !(search->flags & SPF_UNTRUSTED))
				continue;
			if (!((lflags & FSLF_IGNOREBASEDEPTH) && (search->flags & SPF_BASEPATH)))
				depth += ((search->flags & SPF_EXPLICIT) || (lflags & FSLF_DEPTH_INEXPLICIT));
			fs_finds++;
			found = search->handle->FindFile(search->handle, loc, filename, pf);
			if (found)
			{
				if (!(lflags & FSLF_DONTREFERENCE))
				{
					if ((search->flags & fs_referencetype) != fs_referencetype)
						Con_DPrintf("%s became referenced due to %s\n", search->purepath, filename);
					search->flags |= fs_referencetype;
				}
				loc->search = search;
				break;
			}
		}
	}

	/* FTESurf Patch 765: Source searches a map's own pakfile before any game's content;
	   FTE appends it last (SPF_TEMPORARY). On Lex's PC a loose cstrike copy of
	   silkroad/egypt/wall (3).vmt saying $translucent 1 beat surf_monolith's packed
	   one, so its walls blended and wrote no depth. materials/ now tries the map
	   pakfile after every non-addon path and before the SPF_ADDON mounts. */
	if (((lflags & FSLF_IGNOREPURE) || fs_puremode < 2) && found == FF_NOTFOUND &&
		fs_mapmaterials.ival && !Q_strncasecmp(filename, "materials/", 10))
	{
		int mdepth = depth;	//on from the pure walk, as the main loop counts
		for (search = com_searchpaths ; search ; search = search->next)
		{
			if (search->flags & (SPF_ADDON|SPF_TEMPORARY))
				continue;
			if ((lflags & FSLF_SECUREONLY) && (search->flags & SPF_UNTRUSTED))
				continue;
			if (!((lflags & FSLF_IGNOREBASEDEPTH) && (search->flags & SPF_BASEPATH)))
				mdepth += ((search->flags & SPF_EXPLICIT) || (lflags & FSLF_DEPTH_INEXPLICIT));
			fs_finds++;
			found = search->handle->FindFile(search->handle, loc, filename, pf);
			if (found)
				break;
		}
		if (!found)
		{
			for (search = com_searchpaths ; search ; search = search->next)
			{
				// Map-scoped Steam materials are addons, not part of the embedded pak (P2341).
				if ((search->flags & (SPF_TEMPORARY|SPF_ADDON)) != SPF_TEMPORARY || ((lflags & FSLF_SECUREONLY) && (search->flags & SPF_UNTRUSTED)))
					continue;
				fs_finds++;
				//the hash's entry first: an unshadowed packed file is that pak's own (no scan). Only
				//when it names another mount's copy does the pak take a linear scan by name.
				found = search->handle->FindFile(search->handle, loc, filename, pf);
				if (!found && pf)
					found = search->handle->FindFile(search->handle, loc, filename, NULL);
				if (found)
				{
					mdepth++;	//deeper than every mod path: an image-format tie (Image_LocateHighResTexture) goes to the mod
					break;
				}
			}
		}
		if (found)
		{
			if (!(lflags & FSLF_DONTREFERENCE))
			{
				if ((search->flags & fs_referencetype) != fs_referencetype)
					Con_DPrintf("%s became referenced due to %s\n", search->purepath, filename);
				search->flags |= fs_referencetype;
			}
			loc->search = search;
			depth = mdepth;
		}
	}

	if (((lflags & FSLF_IGNOREPURE) || fs_puremode < 2) && found == FF_NOTFOUND)
	{
		// Only reconsider an addon hit, before committing references/depth.
		int base = depth;
		for (search = com_searchpaths ; search ; search = search->next)
		{
			if ((lflags & FSLF_SECUREONLY) && (search->flags & SPF_UNTRUSTED))
				continue;
			if (!((lflags & FSLF_IGNOREBASEDEPTH) && (search->flags & SPF_BASEPATH)))
				depth += ((search->flags & SPF_EXPLICIT) || (lflags & FSLF_DEPTH_INEXPLICIT));
			fs_finds++;
			found = search->handle->FindFile(search->handle, loc, filename, pf);
			if (found == FF_FOUND && *fs_boxsecond && !*preferhint && !com_purepaths && fs_puremode < 2 &&
				FS_IsPortalCubeFile(filename) &&
				(FS_Addon_IsFamily(search, fs_boxsecond, strlen(fs_boxsecond)) ||
				 // A previous map's copy may survive with fs_autounmount 0.
				 ((search->flags & SPF_ADDON) && FS_Cache_IsOurDir(search->logicalpath))))
			{
				searchpath_t *alt;
				for (alt = com_searchpaths; alt; alt = alt->next)
				{
					flocation_t candidate = {0};
					if ((lflags & FSLF_SECUREONLY) && (alt->flags & SPF_UNTRUSTED))
						continue;
					if (!((lflags & FSLF_IGNOREBASEDEPTH) && (alt->flags & SPF_BASEPATH)))
						base += ((alt->flags & SPF_EXPLICIT) || (lflags & FSLF_DEPTH_INEXPLICIT));
					if ((alt->flags & (SPF_TEMPORARY|SPF_UNTRUSTED)) || !FS_Addon_IsFamily(alt, fs_boxfirst, strlen(fs_boxfirst)))
						continue;
					fs_finds++;
					if (alt->handle->FindFile(alt->handle, &candidate, filename, NULL) == FF_FOUND)
					{
						*loc = candidate;
						search = alt;
						depth = base;
						break;
					}
				}
			}
			if (found)
			{
				if (!(lflags & FSLF_DONTREFERENCE))
				{
					if ((search->flags & fs_referencetype) != fs_referencetype)
						Con_DPrintf("%s became referenced due to %s\n", search->purepath, filename);
					search->flags |= fs_referencetype;
				}
				loc->search = search;
				break;
			}
		}
	}
fail:
	if (found != FF_NOTFOUND && found != FF_DIRECTORY && loc->len != -1)
		if (!FS_TASCheckSelectionPurpose(filename, loc->search, readonly_asset))
		{
			loc->search = NULL;
			loc->len = -1;
			found = FF_NOTFOUND;
		}
	if (found == FF_SYMLINK && !(lflags & FSLF_IGNORELINKS))
	{
		static int blocklink;
		if (blocklink < 4 && loc->len < MAX_QPATH)
		{
			//read the link target
			char *s, *b;
			char targname[MAX_QPATH];
			char mergedname[MAX_QPATH];
			targname[loc->len] = 0;
			loc->search->handle->ReadFile(loc->search->handle, loc, targname);

			//properlyish unixify
			while((s = strchr(targname, '\\')))
				*s = '/';
			if (*targname == '/')
				Q_strncpyz(mergedname, targname+1, sizeof(mergedname));
			else
			{
				Q_strncpyz(mergedname, filename, sizeof(mergedname));
				while((s = strchr(mergedname, '\\')))
					*s = '/';
				b = COM_SkipPath(mergedname);
				*b = 0;
				for (s = targname; !strncmp(s, "../", 3) && b > mergedname; )
				{
					s += 3;
					if (b[-1] == '/')
						*--b = 0;
					*b = 0;
					b = strrchr(mergedname, '/');
					if (b)
						*++b = 0;
					else
					{
						//no prefix left.
						*mergedname = 0;
						break;
					}
				}
				b = mergedname + strlen(mergedname);
				Q_strncpyz(b, s, sizeof(mergedname) - (b - mergedname));
			}

			//and locate that instead.
			blocklink++;
			depth = FS_FLocateFilePurpose(mergedname, lflags, loc, readonly_asset);
			blocklink--;
			if (!loc->search)
				Con_Printf("Symlink %s -> %s (%s) is dead\n", filename, targname, mergedname);
			return depth;
		}
	}

/*	if (len>=0)
	{
		if (loc)
			Con_Printf("Found %s:%i\n", loc->rawname, loc->len);
		else
			Con_Printf("Found %s\n", filename);
	}
	else
		Con_Printf("Failed\n");
*/
	if (found == FF_NOTFOUND || found == FF_DIRECTORY || loc->len == -1)
	{
		if (lflags & FSLF_DEEPONFAILURE)
			return 0x7fffffff;	//if we're asking for depth, the file is reported to be so far into the filesystem as to be irrelevant.
		return 0;
	}

	/* ftesurf (P186): the asset cache's harvest hook.

	This is the one funnel every lookup passes through -- FS_OpenVFS, FS_MallocFile,
	COM_LoadFile, the hl2 plugin's material and model loads, all of it -- so hooking it
	catches assets a static dependency walk cannot predict, including anything loaded
	lazily minutes into a run.  That is the whole reason the harvest observes rather than
	re-implementing tools/mapdeps.py in C.

	`filename` here is the CLEANED name (FS_GetCleanPath above, or the hash's own key), which
	is exactly the name FS_WriteFile will want later, and loc->search is the TOP hit -- the
	loops above break on the first success -- so a name only reaches the cache if nothing of
	higher priority provides it.

	Note this fires on a successful LOCATE, not on a read, so a bare "does this exist" probe
	is harvested too.  That is deliberate and cheap: a probe that succeeded is a file the map
	asked about, and over-harvesting costs disk, while under-harvesting costs a wrong render.

	Everything expensive is behind two loads and a flag test, because this runs on the hot
	path and on loader threads. */
	if (loc->search && !(lflags & FSLF_UNCACHED))
		FS_Cache_Note(filename, loc->search);

	return depth+1;
}

//returns the location's root package (or gamedir).
//(aka: loc->search->purepath, but stripping contained nested packs)
int FS_FLocateFile(const char *filename, unsigned int lflags, flocation_t *loc)
{
	return FS_FLocateFilePurpose(filename,lflags,loc,false);
}

const char *FS_GetRootPackagePath(flocation_t *loc)
{
	searchpath_t *sp, *search;

	for (sp = loc->search; ;)
	{
		for (search = com_searchpaths; search; search = search->next)
		{
			if (search != sp)
				if (search->handle->GeneratePureCRC) //only consider files that have a pure hash. this excludes system paths
					if (!strncmp(search->purepath, sp->purepath, strlen(search->purepath)))
						if (sp->purepath[strlen(search->purepath)] == '/')	//also ensures that the path gets shorter, avoiding infinite loops as it fights between base+home dirs.
							break;
		}
		if (search)
			sp = search;
		else
			break;
	}

	//
	if (sp)
		return sp->purepath;
	return NULL;
}

//returns the package/'gamedir/foo.pk3' filename to tell the client to download
//unfortunately foo.pk3 may contain a 'bar.pk3' and downloading dir/foo.pk3/bar.pk3 won't work
//so if loc->search is dir/foo.pk3/bar.pk3 find dir/foo.pk3 instead
const char *FS_GetPackageDownloadFilename(flocation_t *loc)
{
	searchpath_t *sp, *search;

	for (sp = loc->search; ;)
	{
		for (search = com_searchpaths; search; search = search->next)
		{
			if (search != sp)
				if (search->handle->GeneratePureCRC) //only consider files that have a pure hash. this excludes system paths
					if (!strncmp(search->purepath, sp->purepath, strlen(search->purepath)))
						if (sp->purepath[strlen(search->purepath)] == '/')	//also ensures that the path gets shorter, avoiding infinite loops as it fights between base+home dirs.
							break;
		}
		if (search)
			sp = search;
		else
			break;
	}

	if (sp && strchr(sp->purepath, '/') && sp->handle->GeneratePureCRC)	//never allow any packages that are directly sitting in the basedir.
		return sp->purepath;
	return NULL;
}
qboolean FS_GetLocationForPackageHandle(flocation_t *loc, searchpathfuncs_t *spath, const char *fname)
{
	searchpath_t *search;
	if (!FS_TASCheckName(fname)) return false;
	for (search = com_searchpaths; search; search = search->next)
	{
		if (search->handle == spath)
		{
			loc->search = search;
			if (!FS_TASCheckSelection(fname, search)) { loc->search = NULL; return false; }
			return spath->FindFile(spath, loc, fname, NULL) == FF_FOUND;
		}
	}
	return false;
}
const char *FS_WhichPackForLocation(flocation_t *loc, unsigned int flags)
{
	char *ret;
	if (!loc->search)
		return NULL;	//huh? not a valid location.

	if (flags & WP_FULLPATH)
	{
		if (flags & WP_REFERENCE)
			loc->search->flags |= SPF_REFERENCED;
		return loc->search->purepath;
	}
	else
	{
		ret = strchr(loc->search->purepath, '/');
		if (ret)
		{
			ret++;
			if (!strchr(ret, '/'))
			{
				if (flags & WP_REFERENCE)
					loc->search->flags |= SPF_REFERENCED;
				return ret;
			}
		}
	}
	return NULL;
}

searchpath_t *FS_GetPackage(const char *package)
{
	searchpath_t	*search;

	for (search = com_searchpaths ; search ; search = search->next)
	{
		if (!Q_strcasecmp(package, search->purepath))
			return search;
	}
	return NULL;
}
/*requires extension*/
qboolean FS_GetPackageDownloadable(const char *package)
{
	searchpath_t	*search = FS_GetPackage(package);

	if (search)
		return !(search->flags & SPF_COPYPROTECTED);
	return false;
}

char *FS_GetPackHashes(char *buffer, int buffersize, qboolean referencedonly)
{
	searchpath_t	*search;
	buffersize--;
	*buffer = 0;

	if (com_purepaths)
	{
		for (search = com_purepaths ; search ; search = search->nextpure)
		{
			Q_strncatz(buffer, va("%i ", search->crc_check), buffersize);
		}
		return buffer;
	}
	else
	{
		for (search = com_searchpaths ; search ; search = search->next)
		{
			//nettest: never advertise SPF_ADDON game-mounts (HL2/CS:S/CoD etc.) to clients — they carry
			//absolute Steam purepaths, so the client builds "C:/dlcache/games/..." which FS_GetCleanPath
			//rejects, looping the connect forever (never spawns). Addon mounts have "no pure/server
			//semantics" by design (see SPF_ADDON in fs.h; FS_EnumerateNonAddonFiles filters them the same way).
			if (search->crc_check && !(search->flags & SPF_ADDON))
			{
				Q_strncatz(buffer, va("%i ", search->crc_check), buffersize);
			}
		}
		return buffer;
	}
}
/*
referencedonly=0: show all paks
referencedonly=1: show only paks that are referenced (q3-compat)
referencedonly=2: show all paks, but paks that are referenced are prefixed with a star
ext=0: hide extensions (q3-compat)
ext=1: show extensions.
*/
char *FS_GetPackNames(char *buffer, int buffersize, int referencedonly, qboolean ext)
{
	char temp[MAX_OSPATH];
	searchpath_t	*search;
	buffersize--;
	*buffer = 0;

	if (com_purepaths)
	{
		for (search = com_purepaths ; search ; search = search->nextpure)
		{
			if (referencedonly == 0 && !(search->flags & SPF_REFERENCED))
				continue;
			if (referencedonly == 2 && (search->flags & SPF_REFERENCED))
				Q_strncatz(buffer, "*", buffersize);

			if (!ext)
			{
				COM_StripExtension(search->purepath, temp, sizeof(temp));
				Q_strncatz(buffer, va("%s ", temp), buffersize);
			}
			else
			{
				Q_strncatz(buffer, va("%s ", search->purepath), buffersize);
			}
		}
		return buffer;
	}
	else
	{
		for (search = com_searchpaths ; search ; search = search->next)
		{
			//nettest: never advertise SPF_ADDON game-mounts to clients (see FS_GetPackHashes above) — their
			//absolute Steam purepaths break the client's dlcache path and loop the connect forever.
			if (search->crc_check && !(search->flags & SPF_ADDON))
			{
				if (referencedonly == 0 && !(search->flags & SPF_REFERENCED))
					continue;
				if (referencedonly == 2 && (search->flags & SPF_REFERENCED))
				{
					// '*' prefix is meant to mean 'referenced'.
					//really all that means to the client is that it definitely wants to download it.
					//if its copyrighted, the client shouldn't try to do so, as it won't be allowed.
					if (!(search->flags & SPF_COPYPROTECTED))
						Q_strncatz(buffer, "*", buffersize);
				}

				if (!ext)
				{
					COM_StripExtension(search->purepath, temp, sizeof(temp));
					Q_strncatz(buffer, va("%s ", temp), buffersize);
				}
				else
				{
					Q_strncatz(buffer, va("%s ", search->purepath), buffersize);
				}
			}
		}
		return buffer;
	}
}

void FS_ReferenceControl(unsigned int refflag, unsigned int resetflags)
{
	searchpath_t	*s;

	refflag &= SPF_REFERENCED;
	resetflags &= SPF_REFERENCED;

	if (resetflags)
	{
		for (s=com_searchpaths ; s ; s=s->next)
		{
			s->flags &= ~resetflags;
		}
	}

	fs_referencetype = refflag;
}

//outbuf might not be written into
static const char *FS_GetCleanPath(const char *pattern, qboolean silent, char *outbuf, int outlen)
{
	const char *s;
	char *o;
	char *seg;
	char *end = outbuf + outlen;
	static float throttletimer;

	s = pattern;
	seg = o = outbuf;
	if (!pattern || !*pattern)
	{
		Con_ThrottlePrintf(&throttletimer, 0, "Error: Empty filename\n");
		return NULL;
	}
	for(;;)
	{
		if (o == end)
		{
			Con_ThrottlePrintf(&throttletimer, 0, "Error: filename too long\n");
			return NULL;
		}
		if (*s == ':')
		{
			if (s == pattern+1 && (s[1] == '/' || s[1] == '\\'))
				Con_ThrottlePrintf(&throttletimer, 0, "Error: absolute path in filename %s\n", pattern);
			else
				Con_ThrottlePrintf(&throttletimer, 0, "Error: alternative data stream in filename %s\n", pattern);
			return NULL;
		}
		else if (*s == '\\' || *s == '/' || !*s)
		{	//end of segment
			if (o == seg)
			{
				if (o == outbuf)
				{
					Con_ThrottlePrintf(&throttletimer, 0, "Error: absolute path in filename %s\n", pattern);
					return NULL;
				}
				if (!*s)
				{
					*o++ = '\0';
					break;
				}
				Con_ThrottlePrintf(&throttletimer, 0, "Error: empty directory name (%s)\n", pattern);
				s++;
				continue;
			}
			//ignore any leading spaces in the name segment
			//it should just make more stuff invalid
			while (*seg == ' ')
				seg++;
			if (!seg[0])
			{
				Con_ThrottlePrintf(&throttletimer, 0, "Error: No filename (%s)\n", pattern);
				return NULL;
			}
			if (seg[0] == '.')
			{
				if (o == seg+1)
					Con_ThrottlePrintf(&throttletimer, 0, "Error: source directory (%s)\n", pattern);
				else if (seg[1] == '.')
					Con_ThrottlePrintf(&throttletimer, 0, "Error: parent directory (%s)\n", pattern);
				else
					Con_ThrottlePrintf(&throttletimer, 0, "Error: hidden name (%s)\n", pattern);
				return NULL;
			}
#if defined(_WIN32) || defined(__CYGWIN__)
			//in win32, we use the //?/ trick to get around filename length restrictions.
			//4-letter reserved paths: comX, lptX
			//we'll allow this elsewhere to save cycles, just try to avoid running it on a fat32 or ntfs filesystem from linux
			if (((seg[0] == 'c' || seg[0] == 'C') &&
				 (seg[1] == 'o' || seg[1] == 'O') &&
				 (seg[2] == 'm' || seg[2] == 'M') &&
				 (seg[3] >= '0' && seg[3] <= '9')) ||
				((seg[0] == 'l' || seg[0] == 'L') &&
				 (seg[1] == 'p' || seg[1] == 'P') &&
				 (seg[2] == 't' || seg[2] == 'T') &&
				 (seg[3] >= '0' && seg[3] <= '9')))
			{
				if (o == seg+4 || seg[4] == ' '|| seg[4] == '\t' || seg[4] == '.')
				{
					Con_ThrottlePrintf(&throttletimer, 0, "Error: reserved name in path (%c%c%c%c in %s)\n", seg[0], seg[1], seg[2], seg[3], pattern);
					return NULL;
				}
			}
			//3 letter reserved paths: con, nul, prn
			if (((seg[0] == 'c' || seg[0] == 'C') &&
				 (seg[1] == 'o' || seg[1] == 'O') &&
				 (seg[2] == 'n' || seg[2] == 'N')) ||
				((seg[0] == 'p' || seg[0] == 'P') &&
				 (seg[1] == 'r' || seg[1] == 'R') &&
				 (seg[2] == 'n' || seg[2] == 'N')) ||
				((seg[0] == 'n' || seg[0] == 'N') &&
				 (seg[1] == 'u' || seg[1] == 'U') &&
				 (seg[2] == 'l' || seg[2] == 'L')))
			{
				if (o == seg+3 || seg[3] == ' '|| seg[3] == '\t' || seg[3] == '.')
				{
					Con_ThrottlePrintf(&throttletimer, 0, "Error: reserved name in path (%c%c%c in %s)\n", seg[0], seg[1], seg[2], pattern);
					return NULL;
				}
			}
#endif

			if (*s++)
				*o++ = '/';
			else
			{
				*o++ = '\0';
				break;
			}
			seg = o;
		}
		else
			*o++ = *s++;
	}

//	Sys_Printf("%s changed to %s\n", pattern, outbuf);
	return outbuf;
}

static vfsfile_t *VFS_Filter(const char *filename, vfsfile_t *handle)
{
//	char *ext;
	if (!filename)
		return handle;	//block any filtering (so we don't do stupid stuff like having servers pre-decompressing when downloading)
	if (!handle || !handle->ReadBytes || handle->seekstyle == SS_UNSEEKABLE)	//only on readonly files for which we can undo any header read damage
		return handle;
//	if (handle->seekstyle == SS_SLOW)
//		return handle;	//we only peek at the header, so rewinding shouldn't be too expensive at least...
//	const char *ext = COM_GetFileExtension(filename, NULL);
#ifdef AVAIL_XZDEC
//	if (!Q_strcasecmp(ext, ".xz"))
	{
		vfsfile_t *nh;
		nh = FS_XZ_DecompressReadFilter(handle);
		if (nh!=handle)
			return nh;
	}
#endif
#ifdef AVAIL_GZDEC
//	if (!Q_strcasecmp(ext, ".gz"))
	{
		return FS_DecompressGZip(handle, NULL);
	}
#endif
	return handle;
}

static qboolean FS_NativePath(const char *fname, enum fs_relative relativeto, char *out, int outlen, qboolean fordisplay)
{
	flocation_t loc;
	int i;
	char cleanname[MAX_QPATH];
	char *last;
	qboolean wasbase;	//to handle out-of-order base/game dirs.
	int nlen;

	if (!fs_hidesyspaths.ival)
		fordisplay = false;	//just show system paths

	if (relativeto == FS_SYSTEM)
	{
		//system is already the native path. we can just pass it through. perhaps we should clean it up first however, although that's just making sure all \ are /	
		if (fordisplay)
		{
			if (com_homepathenabled && !strncmp(fname, com_homepath, strlen(com_homepath)))	//'FS_HOME'
				Q_snprintfz(out, outlen, "$homedir/%s", fname+strlen(com_homepath));
			else if (!strncmp(fname, com_gamepath, strlen(com_gamepath)))					//FS_ROOT-THAT-ISNT-HOME
				Q_snprintfz(out, outlen, "$basedir/%s", fname+strlen(com_gamepath));
			else if (host_parms.binarydir && !strncmp(fname, host_parms.binarydir, strlen(host_parms.binarydir)))	//FS_BINARYDIR
				Q_snprintfz(out, outlen, "$bindir/%s", fname+strlen(host_parms.binarydir));
#ifdef FTE_LIBRARY_PATH
			else if (!strncmp(fname, STRINGIFY(FTE_LIBRARY_PATH)"/", strlen(STRINGIFY(FTE_LIBRARY_PATH)"/")))	//FS_LIBRARYDIR
				Q_snprintfz(out, outlen, "$libdir/%s", fname+strlen(STRINGIFY(FTE_LIBRARY_PATH)"/"));
#endif
			else	//should try bindir
				Q_snprintfz(out, outlen, "$system/%s", COM_SkipPath(fname));			//FS_SYSTEM :(
		}
		else
			Q_snprintfz(out, outlen, "%s", fname);

#ifdef _WIN32
		for (; *out; out++)
		{
			if (*out == '\\')
				*out = '/';
		}
#endif
		return true;
	}

	if (*fname == 0)
	{
		//this is sometimes used to query the actual path.
		//don't alow it for other stuff though.
		//ftesurf (P197): FS_GAMECACHE joins that list.  The asset cache genuinely wants the
		//DIRECTORY -- to open a handle over it for fs_cache_info/fs_cache_clear, and to test
		//whether an automounted path is one of its own -- and there is no file to name.
		//Getting `false` back here silently is what made FS_Cache_IsOurDir answer "no" for
		//every path, which let a cached load harvest out of its own cache and rewrite the
		//manifest with the cache directory in place of the pack.  Caught by reading the
		//manifest the run produced, not by the run failing.
		if (relativeto != FS_ROOT && relativeto != FS_BINARYPATH && relativeto != FS_LIBRARYPATH && relativeto != FS_GAMEONLY && relativeto != FS_GAMECACHE)
			return false;
	}
	else
	{
		fname = FS_GetCleanPath(fname, false, cleanname, sizeof(cleanname));
		if (!fname)
			return false;
	}

	switch (relativeto)
	{
	case FS_GAME: //this is really for diagnostic type stuff...
		if (FS_FLocateFile(fname, FSLF_IFFOUND, &loc))
		{
			if (fordisplay)
			{
				if (!strncmp(com_homepath, loc.search->logicalpath, strlen(com_homepath)))
					nlen = Q_snprintfz(out, outlen, "$homedir/%s/%s", loc.search->purepath, fname);
				else
					nlen = Q_snprintfz(out, outlen, "$basedir/%s/%s", loc.search->purepath, fname);
			}
			else
				nlen = Q_snprintfz(out, outlen, "%s/%s", loc.search->logicalpath, fname);
			break;
		}
		//fallthrough
	case FS_GAMEONLY:
		if (com_homepathenabled)
			nlen = Q_snprintfz(out, outlen, "%s%s/%s", fordisplay?"$homedir/":com_homepath, gamedirfile, fname);
		else
			nlen = Q_snprintfz(out, outlen, "%s%s/%s", fordisplay?"$basedir/":com_gamepath, gamedirfile, fname);
		break;
	case FS_LIBRARYPATH:
#ifdef FTE_LIBRARY_PATH
		if (fordisplay)
			nlen = Q_snprintfz(out, outlen, "$libdir/%s", fname);
		else
			nlen = Q_snprintfz(out, outlen, STRINGIFY(FTE_LIBRARY_PATH)"/%s", fname);
		break;
#else
		return false;
#endif
	case FS_BINARYPATH:
		if (host_parms.binarydir && *host_parms.binarydir)
			nlen = Q_snprintfz(out, outlen, "%s%s", fordisplay?"$bindir/":host_parms.binarydir, fname);
		else
			nlen = Q_snprintfz(out, outlen, "%s%s", fordisplay?"$basedir/":host_parms.basedir, fname);
		break;
	case FS_ROOT:
		if (com_installer)
			return false;
		if (com_homepathenabled)
			nlen = Q_snprintfz(out, outlen, "%s%s", fordisplay?"$homedir/":com_homepath, fname);
		else
			nlen = Q_snprintfz(out, outlen, "%s%s", fordisplay?"$basedir/":com_gamepath, fname);
		break;

	case FS_BASEGAMEONLY:	// fte/
		last = NULL;
		for (i = 0; i < countof(fs_manifest->gamepath); i++)
		{
			if (fs_manifest && (fs_manifest->gamepath[i].flags&GAMEDIR_BASEGAME) && fs_manifest->gamepath[i].path)
			{
				if (fs_manifest->gamepath[i].flags & GAMEDIR_SPECIAL)
					continue;
				last = fs_manifest->gamepath[i].path;
			}
		}
		if (!last)
			return false;	//eep?
		if (com_homepathenabled)
			nlen = Q_snprintfz(out, outlen, "%s%s/%s", fordisplay?"$homedir/":com_homepath, last, fname);
		else
			nlen = Q_snprintfz(out, outlen, "%s%s/%s", fordisplay?"$basedir/":com_gamepath, last, fname);
		break;
	case FS_PUBGAMEONLY:	// $gamedir/ or qw/ but not fte/
		last = NULL;
		wasbase = true;
		for (i = 0; i < countof(fs_manifest->gamepath); i++)
		{
			if (fs_manifest && fs_manifest->gamepath[i].path)
			{
				qboolean isbase = fs_manifest->gamepath[i].flags&GAMEDIR_BASEGAME;
				if (fs_manifest->gamepath[i].flags&(GAMEDIR_PRIVATE|GAMEDIR_SPECIAL))
					continue;
				if (isbase && !wasbase)
					continue;
				wasbase = isbase;
				last = fs_manifest->gamepath[i].path;
			}
		}
		if (!last)
			return false;	//eep?
		if (com_homepathenabled)
			nlen = Q_snprintfz(out, outlen, "%s%s/%s", fordisplay?"$homedir/":com_homepath, last, fname);
		else
			nlen = Q_snprintfz(out, outlen, "%s%s/%s", fordisplay?"$basedir/":com_gamepath, last, fname);
		break;
	case FS_PUBBASEGAMEONLY:	// qw/ (fixme: should be the last non-private basedir)
		last = NULL;
		for (i = 0; i < countof(fs_manifest->gamepath); i++)
		{
			if (fs_manifest && (fs_manifest->gamepath[i].flags&GAMEDIR_BASEGAME) && fs_manifest->gamepath[i].path)
			{
				if (fs_manifest->gamepath[i].flags&(GAMEDIR_PRIVATE|GAMEDIR_SPECIAL))
					continue;
				last = fs_manifest->gamepath[i].path;
			}
		}
		if (!last)
			return false;	//eep?
		if (com_homepathenabled)
			nlen = Q_snprintfz(out, outlen, "%s%s/%s", fordisplay?"$homedir/":com_homepath, last, fname);
		else
			nlen = Q_snprintfz(out, outlen, "%s%s/%s", fordisplay?"$basedir/":com_gamepath, last, fname);
		break;
	case FS_GAMEDOWNLOADS:	//nettest P38, ftesurf P330: $gamedir/downloads/ - client downloads land INSIDE the active gamedir, in their own directory. Mirror FS_GAMEONLY plus one path component; must match the mount derived from gamedirfile in FS_ReloadPackFilesFlags.
		if (!*gamedirfile)
			return false;
		if (com_homepathenabled)
			nlen = Q_snprintfz(out, outlen, "%s%s/downloads/%s", fordisplay?"$homedir/":com_homepath, gamedirfile, fname);
		else
			nlen = Q_snprintfz(out, outlen, "%s%s/downloads/%s", fordisplay?"$basedir/":com_gamepath, gamedirfile, fname);
		break;
	case FS_GAMECACHE:	//ftesurf P186, P330: $gamedir/cache/ - the runtime asset cache, inside the gamedir in its own directory. Must match the mount in FS_ReloadPackFilesFlags.
		if (!*gamedirfile)
			return false;
		if (com_homepathenabled)
			nlen = Q_snprintfz(out, outlen, "%s%s/cache/%s", fordisplay?"$homedir/":com_homepath, gamedirfile, fname);
		else
			nlen = Q_snprintfz(out, outlen, "%s%s/cache/%s", fordisplay?"$basedir/":com_gamepath, gamedirfile, fname);
		break;
	default:
		Sys_Error("FS_NativePath case not handled\n");
	}
	return nlen < outlen;
}

qboolean FS_SystemPath(const char *fname, enum fs_relative relativeto, char *out, int outlen)
{
	return FS_NativePath(fname, relativeto, out, outlen, false);
}
qboolean FS_ValidateExternalDirectory(qboolean (*outside)(const char *root, void *context), void *context)
{
	searchpath_t *search;
	unsigned int count = 0;
	qboolean valid;
	COM_AssertMainThread("FS_ValidateExternalDirectory");
	if (!outside || !fs_thread_mutex || !com_searchpaths || !*com_gamepath) return false;
	COM_WorkerLock();
	Sys_LockMutex(fs_thread_mutex);
	valid = outside(com_gamepath,context);
	if (valid && com_homepathenabled && *com_homepath) valid = outside(com_homepath,context);
	if (valid && host_parms.basedir && *host_parms.basedir) valid = outside(host_parms.basedir,context);
	if (valid && host_parms.binarydir && *host_parms.binarydir) valid = outside(host_parms.binarydir,context);
	for (search = com_searchpaths; valid && search; search = search->next)
	{
		if (++count > 4096) {valid = false; break;}
		if (!(search->flags & SPF_ISDIR)) continue;
		if ((search->flags & SPF_VIRTUAL) || !*search->logicalpath || !outside(search->logicalpath,context)) valid = false;
	}
	Sys_UnlockMutex(fs_thread_mutex);
	COM_WorkerUnlock();
	return valid;
}
qboolean FS_DisplayPath(const char *fname, enum fs_relative relativeto, char *out, int outlen)
{
	if (outlen)
		*out = 0;
	return FS_NativePath(fname, relativeto, out, outlen, true);
}

//returns false to stop the enumeration. check the return value of the fs enumerator to see if it was canceled by this return value.
static int QDECL FS_NullFSEnumerator(const char *fname, qofs_t fsize, time_t mtime, void *parm, searchpathfuncs_t *spath)
{
	return false;
}

//opens a file in the same (writable) path that contains an existing version of the file or one of the other patterns listed
vfsfile_t *FS_OpenWithFriends(const char *fname, char *displayname, size_t displaynamesize, int numfriends, ...)
{
	searchpath_t *search;
	searchpath_t *lastwritable = NULL;
	flocation_t loc;
	va_list ap;
	int i;
	char cleanname[MAX_QPATH];

	fname = FS_GetCleanPath(fname, false, cleanname, sizeof(cleanname));
	if (!fname)
		return NULL;

	for (search = com_searchpaths; search ; search = search->next)
	{
		if ((search->flags & SPF_EXPLICIT) && (search->flags & SPF_WRITABLE))
			lastwritable = search;
		if (search->handle->FindFile(search->handle, &loc, fname, NULL))
			break;
		
		va_start(ap, numfriends);
		for (i = 0; i < numfriends; i++)
		{
			char *path = va_arg(ap, char*);
			if (!search->handle->EnumerateFiles(search->handle, path, FS_NullFSEnumerator, NULL))
				break;
		}
		va_end(ap);
		if (i < numfriends)
			break;
	}
	if (lastwritable)
	{
		char sysname[MAX_OSPATH];
		vfsfile_t *f;
		//figure out the system path
		Q_strncpyz(sysname, lastwritable->logicalpath, sizeof(sysname));
		FS_CleanDir(sysname, sizeof(sysname));
		Q_strncatz(sysname, fname, sizeof(sysname));

		//create the dir if needed and open the file.
		COM_CreatePath(sysname);
		f = VFSOS_Open(sysname, "wbp");

		if (fs_hidesyspaths.ival)
		{
			if (*com_homepath && !strncmp(com_homepath, lastwritable->logicalpath, strlen(com_homepath)))
				Q_snprintfz(displayname, displaynamesize, "$homedir/%s/%s", lastwritable->purepath, fname);
			else
				Q_snprintfz(displayname, displaynamesize, "$basedir/%s/%s", lastwritable->purepath, fname);
		}
		else
			Q_strncpyz(displayname, sysname, displaynamesize);
		return f;
	}
	FS_DisplayPath(fname, FS_GAMEONLY, displayname, displaynamesize);
	return NULL;
}

//returns false if the string didn't fit. we're not trying to be clever and reallocate the buffer
static qboolean try_snprintf(char *buffer, size_t size, const char *format, ...)
{
	size_t ret;
	va_list		argptr;

	va_start (argptr, format);
#ifdef _WIN32
#undef _vsnprintf
	ret = _vsnprintf(buffer, size, format, argptr);
#define _vsnprintf unsafe_vsnprintf
#else
	ret = vsnprintf (buffer, size, format,argptr);
#endif
	va_end (argptr);
	if (ret > size-1)	//should cope with microsoft's -1s and linuxes total-length return values.
		return false;
	return true;
}

/*locates and opens a file
modes:
r = read
w = write
a = append
t = text mode (because windows sucks). binary is otherwise assumed.
p = persist (ie: saved games and configs, but not downloads or large content)
*/
vfsfile_t *QDECL FS_OpenVFS(const char *filename, const char *mode, enum fs_relative relativeto)
{
	char cleanname[MAX_QPATH];
	char fullname[MAX_OSPATH];
	flocation_t loc;
	vfsfile_t *vfs;

	//eventually, this function will be the *ONLY* way to get at files

	fs_accessed_time = realtime;
	if (relativeto != FS_SYSTEM && strncmp(filename,"file:",5))
		if (!strchr(mode,'w') && !strchr(mode,'a') && !strchr(mode,'+'))
			if (!FS_TASCheckName(filename)) return NULL;

	if (fs_readonly && *mode == 'w')
		return NULL;

	if (!strncmp(filename, "file:", 5))
	{
		if (fs_allowfileuri || relativeto == FS_SYSTEM)
		{
			if (Sys_ResolveFileURL(filename, strlen(filename), fullname, sizeof(fullname)))
				return VFSOS_Open(fullname, mode);
		}
		return NULL;
	}

	if (relativeto == FS_SYSTEM)
		return VFSOS_Open(filename, mode);

	//blanket-bans

	filename = FS_GetCleanPath(filename, false, cleanname, sizeof(cleanname));
	if (!filename)
		return NULL;

#ifdef _DEBUG
	if (strcmp(mode, "rb") && strcmp(mode, "rbn"))
		if (strcmp(mode, "r+b"))
			if (strcmp(mode, "wb"))
				if (strcmp(mode, "w+b"))
					if (strcmp(mode, "ab"))
						if (strcmp(mode, "wbp"))
							return NULL; //urm, unable to write/append
#endif

	//if there can only be one file (eg: write access) find out where it is.
	switch (relativeto)
	{
	case FS_GAMEONLY:	//OS access only, no paks. Used for (re)writing files.
		vfs = NULL;
		//FIXME: go via a searchpath, because then the fscache can be selectively updated
		if (com_homepathenabled)
		{
			if (gameonly_homedir)
			{
				if ((*mode == 'w' && gameonly_homedir->handle->CreateFile)	//Patch 388: was gameonly_gamedir's, which may be NULL here
						? gameonly_homedir->handle->CreateFile(gameonly_homedir->handle, &loc, filename)
						: gameonly_homedir->handle->FindFile  (gameonly_homedir->handle, &loc, filename, NULL))
					vfs = gameonly_homedir->handle->OpenVFS   (gameonly_homedir->handle, &loc, mode);
				else
					vfs = NULL;
			}
			else
			{
				if (!try_snprintf(fullname, sizeof(fullname), "%s%s/%s", com_homepath, gamedirfile, filename))
					return NULL;
				if (*mode == 'w')
					COM_CreatePath(fullname);
				vfs = VFSOS_Open(fullname, mode);
			}
		}
		if (!vfs && *gamedirfile)
		{
			if (gameonly_gamedir)
			{
				if ((*mode == 'w' && gameonly_gamedir->handle->CreateFile)
						? gameonly_gamedir->handle->CreateFile(gameonly_gamedir->handle, &loc, filename)
						: gameonly_gamedir->handle->FindFile  (gameonly_gamedir->handle, &loc, filename, NULL))
					vfs = gameonly_gamedir->handle->OpenVFS   (gameonly_gamedir->handle, &loc, mode);
				else
					vfs = NULL;
			}
			else
			{
				if (!try_snprintf(fullname, sizeof(fullname), "%s%s/%s", com_gamepath, gamedirfile, filename))
					return NULL;
				if (*mode == 'w')
					COM_CreatePath(fullname);
				vfs =  VFSOS_Open(fullname, mode);
			}
		}
		if (vfs || !(*mode == 'w' || *mode == 'a'))
			return vfs;
		//fall through
	case FS_GAMEDOWNLOADS:		//nettest P38: used for $gamedir_downloads/* (loose client downloads). MUST be handled here or FS_OpenVFS hits the Sys_Error default below.
	case FS_GAMECACHE:			//ftesurf P186: used for $gamedir_cache/* (the harvested asset cache), for both the writes and the manifest reads. Same reason: unhandled here means Sys_Error, not a failed open.
	case FS_PUBGAMEONLY:		//used for $gamedir/downloads
	case FS_BASEGAMEONLY:		//used for fte/configs/*
	case FS_PUBBASEGAMEONLY:	//used for qw/skins/*
		if (!FS_SystemPath(filename, relativeto, fullname, sizeof(fullname)))
			return NULL;
		if (*mode == 'w')
			COM_CreatePath(fullname);
		return VFSOS_Open(fullname, mode);
	case FS_GAME:	//load from paks in preference to system paths. overwriting be damned.
		if (!FS_SystemPath(filename, relativeto, fullname, sizeof(fullname)))
			return NULL;
		break;
	case FS_LIBRARYPATH:
	case FS_BINARYPATH:
		if (!FS_SystemPath(filename, relativeto, fullname, sizeof(fullname)))
			return NULL;
		if (*mode == 'w')
			COM_CreatePath(fullname);
		return VFSOS_Open(fullname, mode);
	case FS_ROOT:	//always bypass packs and gamedirs
		if (com_installer)
			return NULL;
		if (com_homepathenabled)
		{
			if (!try_snprintf(fullname, sizeof(fullname), "%s%s", com_homepath, filename))
				return NULL;
			if (*mode == 'w')
				COM_CreatePath(fullname);
			vfs = VFSOS_Open(fullname, mode);
			if (vfs)
				return vfs;
		}
		if (!try_snprintf(fullname, sizeof(fullname), "%s%s", com_gamepath, filename))
			return NULL;
		if (*mode == 'w')
			COM_CreatePath(fullname);
		return VFSOS_Open(fullname, mode);
	default:
		Sys_Error("FS_OpenVFS: Bad relative path (%i)", relativeto);
		break;
	}

	FS_FLocateFile(filename, FSLF_IFFOUND, &loc);

	if (loc.search)
	{
		return loc.search->handle->OpenVFS(loc.search->handle, &loc, mode);
	}

	//if we're meant to be writing, best write to it.
	if (strchr(mode , 'w') || strchr(mode , 'a'))
	{
		COM_CreatePath(fullname);
		return VFSOS_Open(fullname, mode);
	}
	return NULL;
}

qboolean FS_GetLocMTime(flocation_t *location, time_t *modtime)
{
	*modtime = 0;
	if (!location->search->handle->FileStat || !location->search->handle->FileStat(location->search->handle, location, modtime))
		return false;
	return true;
}

/*opens a vfsfile from an already discovered location*/
static vfsfile_t *FS_OpenReadLocationInternal(const char *fname, flocation_t *location, qboolean raw, qboolean readonly_asset)
{
	if (location->search)
	{
		if (!FS_TASCheckSelectionPurpose(fname, location->search, readonly_asset)) return NULL;
		if (readonly_asset && FS_TASCodeAsset(fname) && location->search->origin_kind == FSORIGIN_DIRECTORY)
			return VFS_Filter(raw?NULL:fname, FSSTDIO_OpenReadOnlyData(location->search->handle,location,fname));
		return VFS_Filter(raw?NULL:fname, location->search->handle->OpenVFS(location->search->handle, location, "rb"));
	}
	return NULL;
}
vfsfile_t *FS_OpenReadLocation(const char *fname, flocation_t *location)
{
	return FS_OpenReadLocationInternal(fname,location,false,false);
}
vfsfile_t *FS_OpenReadLocationRaw(const char *fname, flocation_t *location)
{
	return FS_OpenReadLocationInternal(fname,location,true,false);
}
vfsfile_t *FS_OpenReadLocationCode(const char *fname, flocation_t *location)
{
#ifdef __linux__
	char full[MAX_OSPATH], physical[MAX_OSPATH];
#endif
	searchpath_t *source = location->search;
	FS_TASPolicyInit();
	if (fs_tas_policy_enabled && (!source || !source->origin_policy_private))
	{
#ifdef __linux__
		// Execution is a consuming operation, independent of the file's suffix.
		if (fname && source && source->origin_policy_bound && source->origin_kind == FSORIGIN_DIRECTORY && !*source->prefix &&
			try_snprintf(full,sizeof(full),"%s/%s",source->origin_root,fname) &&
			FS_TASCanonical(full,physical,sizeof(physical)) && FS_TASPhysicalClass(physical) == 3)
			return FS_OpenReadLocationInternal(fname,location,false,false);
#endif
		FS_TASPolicyLatchPath("policy_execution",fname?fname:"");
		return NULL;
	}
	return FS_OpenReadLocationInternal(fname,location,false,false);
}

qboolean FS_Rename2(const char *oldf, const char *newf, enum fs_relative oldrelativeto, enum fs_relative newrelativeto)
{
	char oldfullname[MAX_OSPATH];
	char newfullname[MAX_OSPATH];

	if (!FS_SystemPath(oldf, oldrelativeto, oldfullname, sizeof(oldfullname)))
		return false;
	if (!FS_SystemPath(newf, newrelativeto, newfullname, sizeof(newfullname)))
		return false;
	if (!FS_TASCheckOSOpen(oldfullname,"wb") || !FS_TASCheckOSOpen(newfullname,"wb")) return false;

	FS_CreatePath(newf, newrelativeto);
	if (Sys_Rename(oldfullname, newfullname))
	{
		if (oldrelativeto >= FS_GAME)
			FS_FlushFSHashRemoved(oldf);
		if (newrelativeto >= FS_GAME)
			FS_FlushFSHashWritten(newf);
		return true;
	}
	return false;
}
qboolean FS_Rename(const char *oldf, const char *newf, enum fs_relative relativeto)
{
	char cleanold[MAX_QPATH];
	char cleannew[MAX_QPATH];
	if (relativeto != FS_SYSTEM)
	{
		oldf = FS_GetCleanPath(oldf, false, cleanold, sizeof(cleanold));
		newf = FS_GetCleanPath(newf, false, cleannew, sizeof(cleannew));
		if (!oldf || !newf)
			return false;	//FTESurf Patch 1705: a refused path (over MAX_QPATH) was passed on as NULL and the lobby segfaulted (QC frename of a 129-character .owner part)
	}
	return FS_Rename2(oldf, newf, relativeto, relativeto);
}
qboolean FS_Remove(const char *fname, enum fs_relative relativeto)
{
	char fullname[MAX_OSPATH];

	if (!FS_SystemPath(fname, relativeto, fullname, sizeof(fullname)))
		return false;
	if (!FS_TASCheckOSOpen(fullname,"wb")) return false;

	if (Sys_remove (fullname))
	{
		if (relativeto >= FS_GAME)
			FS_FlushFSHashRemoved(fname);
		return true;
	}
	return false;
}
/*FTESurf Patch 2727: puts a file in another's place so that one of the two is whole on the disk at every moment, whatever
  stops the game.  FS_SwapPaths, on the main thread, says where they are; FS_SwapWrite, on any thread, writes the new one
  beside the old and sees it onto the disk; FS_Swap then puts it over the old one in one step, which FS_Rename does not do
  on Windows.  A failure leaves the old file as it was.*/
qboolean FS_SwapPaths(const char *name, enum fs_relative relativeto, char *ospath, char *ostemp, size_t size)
{
	char clean[MAX_QPATH];
	if (fs_readonly)
		return false;
	name = FS_GetCleanPath(name, false, clean, sizeof(clean));
	if (!name || !FS_SystemPath(name, relativeto, ospath, size) || strlen(ospath) + 5 > size || !FS_TASCheckOSOpen(ospath, "wb"))
		return false;
	Q_snprintfz(ostemp, size, "%s.tmp", ospath);
	return true;
}
qboolean FS_SwapWrite(const char *ostemp, const void *data, size_t len)
{
	qboolean okay;
#ifdef _WIN32
	wchar_t wide[MAX_OSPATH];
	DWORD put = 0;
	HANDLE h = CreateFileW(widen(wide, sizeof(wide), ostemp), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	okay = WriteFile(h, data, (DWORD)len, &put, NULL) && put == len && FlushFileBuffers(h);
	if (!CloseHandle(h))
		okay = false;
#else
	FILE *f = fopen(ostemp, "wb");
	if (!f)
		return false;
	okay = fwrite(data, 1, len, f) == len && !fflush(f);
#ifdef __unix__
	if (okay && fsync(fileno(f)) && errno != EINVAL && errno != ENOSYS)	//those two: a filesystem without it
		okay = false;
#endif
	if (fclose(f))
		okay = false;
#endif
	if (!okay)
		Sys_remove(ostemp);
	return okay;
}
qboolean FS_Swap(const char *name, enum fs_relative relativeto, const char *ospath, const char *ostemp)
{
#ifdef _WIN32
	wchar_t oldwide[MAX_OSPATH], newwide[MAX_OSPATH];
	if (!MoveFileExW(widen(oldwide, sizeof(oldwide), ostemp), widen(newwide, sizeof(newwide), ospath), MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))
#else
	if (rename(ostemp, ospath))
#endif
	{
		Sys_remove(ostemp);
		return false;
	}
	if (relativeto >= FS_GAME)
		FS_FlushFSHashWritten(name);
	return true;
}
static int QDECL FS_RemoveTreeCallback(const char *fname, qofs_t fsize, time_t mtime, void *parm, searchpathfuncs_t *spath)
{
	char fullname[MAX_OSPATH];
	if (*fname && fname[strlen(fname)-1] == '/')
	{
		Q_snprintfz(fullname, sizeof(fullname), "%s*", fname);
		if (!spath->EnumerateFiles(spath, fullname, FS_RemoveTreeCallback, NULL))
			return false;
	}
	if (!spath->RemoveFile)
		return false;	//can't remove...

	if (!spath->RemoveFile(spath, fname))
	{
		Con_Printf("Unable to delete %s\n", fname);
		return false;	//remove failed
	}
	FS_RebuildFSHash_Update(fname);
	return true;
}
qboolean FS_RemoveTree(searchpathfuncs_t *pathhandle, const char *fname)
{	//this requires that the searchpath a) supports remove. b) supports listing directories...
	//path is expected to have a trailing /

	/*char cleaned[MAX_QPATH];
	fname = FS_GetCleanPath(fname, false, cleaned, sizeof(cleaned));
	if (!fname)
		return false;*/

	if (fs_readonly)
		return false;

	//FIXME: don't cross filesystems.
	//FIXME: remove dir symlinks instead of the target's contents.
	if (FS_RemoveTreeCallback(fname, 0, 0, NULL, pathhandle))
		return true;
	return false;
}

//create a path for the given filename (dir-only must have trailing slash)
//a directory named with a wildcard can't be listed again: every path to it reads as a pattern
qboolean FS_PatternInDirectory(const char *fname)
{
	const char *w = strpbrk(fname, "*?");
	return w && strpbrk(w, "/\\");
}
void FS_CreatePath(const char *pname, enum fs_relative relativeto)
{
	char fullname[MAX_OSPATH];
	if (relativeto != FS_SYSTEM && FS_PatternInDirectory(pname))
		return;
	if (!FS_SystemPath(pname, relativeto, fullname, sizeof(fullname)))
		return;

	COM_CreatePath(fullname);
}

//FIXME: why is this qofs_t and not size_t?!?
void *FS_MallocFile(const char *filename, enum fs_relative relativeto, qofs_t *filesize)
{
	vfsfile_t *f;
	qbyte *buf;
	qofs_t len;

	f = FS_OpenVFS(filename, "rb", relativeto);
	if (!f)
		return NULL;
	len = VFS_GETLEN(f);
	if (filesize)
		*filesize = len;
	if (len >= ~(size_t)0)
	{
		VFS_CLOSE(f);
		Con_Printf(CON_ERROR"File %s: too large\n", filename);
		return NULL;
	}

	buf = (qbyte*)BZ_Malloc(len+1);
	if (!buf)	//this could be a soft error, but I don't want to have to deal with users reporting misc unrelated issues (and frankly most malloc failures are due to OOB writes)
		Sys_Error ("FS_MallocFile: out of memory loading %s", filename);

	((qbyte *)buf)[len] = 0;

	VFS_READ(f, buf, len);
	VFS_CLOSE(f);
	return buf;
}
qboolean FS_WriteFile (const char *filename, const void *data, int len, enum fs_relative relativeto)
{
	vfsfile_t *f;
	FS_CreatePath(filename, relativeto);
	f = FS_OpenVFS(filename, "wbp", relativeto);
	if (!f)
		return false;
	VFS_WRITE(f, data, len);
	VFS_CLOSE(f);

	return true;
}

qboolean FS_Copy(const char *source, const char *dest, enum fs_relative relativesource, enum fs_relative relativedest)
{
	vfsfile_t *d, *s;
	char buffer[8192*8];
	int read;
	qboolean result = false;
	FS_CreatePath(dest, relativedest);
	s = FS_OpenVFS(source, "rb", relativesource);
	if (s)
	{
		d = FS_OpenVFS(dest, "wbp", relativedest);
		if (d)
		{
			result = true;

			for (;;)
			{
				read = VFS_READ(s, buffer, sizeof(buffer));
				if (read <= 0)
					break;
				if (VFS_WRITE(d, buffer, read) != read)
				{
					result = false;
					break;
				}
			}

			VFS_CLOSE(d);

			if (!result)
				FS_Remove(dest, relativedest);
		}
		VFS_CLOSE(s);
	}
	return result;
}

static qbyte	*loadbuf;
static int		loadsize;

/*
============
COM_LoadFile

Filename are reletive to the quake directory.
Always appends a 0 qbyte to the loaded data.
============
*/
qbyte *COM_LoadFile (const char *path, unsigned int locateflags, int usehunk, size_t *filesize)
{
	vfsfile_t *f;
	qbyte *buf;
	qofs_t len;
	flocation_t loc;
	
	locateflags &= ~FSLF_DEEPONFAILURE;	//disable any flags that can't be supported here

	if (!FS_FLocateFile(path, locateflags, &loc) || !loc.search)
		return NULL;	//wasn't found

	if (loc.len > 0x7fffffff)	//don't malloc 5000gb sparse files or anything crazy on a 32bit system...
		return NULL;

	fs_accessed_time = realtime;

	f = loc.search->handle->OpenVFS(loc.search->handle, &loc, "rb");
	if (!f)
		return NULL;

	len = VFS_GETLEN(f);
	if (filesize)
		*filesize = len;

	if (usehunk == 2 || usehunk == 4 || usehunk == 6)
		COM_AssertMainThread("COM_LoadFile+hunk");

	if (usehunk == 0)
		buf = (qbyte*)Z_Malloc (len+1);
	else if (usehunk == 2)
		buf = (qbyte*)Hunk_TempAlloc (len+1);
	else if (usehunk == 4)
	{
		if (len+1 > loadsize)
			buf = (qbyte*)Hunk_TempAlloc (len+1);
		else
			buf = loadbuf;
	}
	else if (usehunk == 5)
		buf = (qbyte*)BZ_Malloc(len+1);
	else if (usehunk == 6)
		buf = (qbyte*)Hunk_TempAllocMore (len+1);
	else
	{
		Sys_Error ("COM_LoadFile: bad usehunk");
		buf = NULL;
	}

	if (!buf)
		Sys_Error ("COM_LoadFile: not enough space for %s", path);

	((qbyte *)buf)[len] = 0;

	VFS_READ(f, buf, len);
	VFS_CLOSE(f);

	return buf;
}

void *FS_LoadMallocFile (const char *path, size_t *fsize)
{
	return COM_LoadFile (path, 0, 5, fsize);
}
qbyte *FS_LoadMallocFileFlags (const char *path, unsigned int locateflags, size_t *fsize)
{
	return COM_LoadFile (path, locateflags, 5, fsize);
}

void *FS_LoadMallocGroupFile(zonegroup_t *ctx, char *path, size_t *fsize, qboolean filters)
{
	char *mem = NULL;
	vfsfile_t *f = FS_OpenVFS(path, "rb", FS_GAME);
	if (f && filters)
		f = VFS_Filter(path, f);
	if (f)
	{
		qofs_t flen = VFS_GETLEN(f);
		int len;
		//FTESurf Patch 1417: an int took the 64-bit length, so one past 2 GB (a corrupt archive entry, a VPK size
		//built with int shifts) reached BZ_Malloc sign-extended and ended the game with an 18-quintillion-byte
		//"BZ_Malloc: Failed" dialog that named no file.  Refused here, by name.
		if (flen > 0x7ffffffe)
		{
			Con_Printf(CON_ERROR "%s: reports %"PRIuQOFS" bytes; not loaded\n", path, flen);
			VFS_CLOSE(f);
			return NULL;
		}
		len = flen;
		if (ctx)
			mem = ZG_Malloc(ctx, len+1);
		else
			mem = BZ_Malloc(len+1);
		if (mem)
		{
			mem[len] = 0;
			if (VFS_READ(f, mem, len) == len)
				*fsize = len;
			else
				mem = NULL;
		}

		VFS_CLOSE(f);
	}
	return mem;
}

qbyte *COM_LoadTempFile (const char *path, unsigned int locateflags, size_t *fsize)
{
	return COM_LoadFile (path, locateflags, 2, fsize);
}
qbyte *COM_LoadTempMoreFile (const char *path, size_t *fsize)
{
	return COM_LoadFile (path, 0, 6, fsize);
}

// uses temp hunk if larger than bufsize
qbyte *QDECL COM_LoadStackFile (const char *path, void *buffer, int bufsize, size_t *fsize)
{
	qbyte	*buf;

	COM_AssertMainThread("COM_LoadStackFile");

	loadbuf = (qbyte *)buffer;
	loadsize = bufsize;
	buf = COM_LoadFile (path, 0, 4, fsize);

	return buf;
}


/*warning: at some point I'll change this function to return only read-only buffers*/
qofs_t FS_LoadFile(const char *name, void **file)
{
	size_t fsz;
	*file = FS_LoadMallocFile (name, &fsz);
	if (!*file)
		return (qofs_t)-1;
	return fsz;
}
void FS_FreeFile(void *file)
{
	BZ_Free(file);
}

//handle->EnumerateFiles on each a:b:c part of the given matches string.
static qboolean FS_EnumerateFilesEach(const searchpath_t *search, searchpathfuncs_t *handle, char *matches, int (QDECL *func)(const char *fname, qofs_t fsize, time_t mtime, void *parm, searchpathfuncs_t *spath), void *parm)
{
	char cleanpath[MAX_QPATH];
	const char *match;
	char *sep;
	for (; matches; matches = sep)
	{
		if (!strncmp(matches, "file:", 5))
		{
			sep = strchr(matches+5, ':');
			continue;
		}
		sep = strchr(matches, ':');
		if (sep)
		{
			*sep = 0;
			match = FS_GetCleanPath(matches, true, cleanpath, sizeof(cleanpath));
			*sep++ = ':';
		}
		else
			match = FS_GetCleanPath(matches, true, cleanpath, sizeof(cleanpath));

		if (match && *match && FS_MayHold(search, match))
			if (!handle->EnumerateFiles(handle, match, func, parm))
				return false;
	}
	return true;
}
static int FS_EnumerateFilesEachSys (const char *syspath, char *matches, int (*func)(const char *, qofs_t, time_t modtime, void *, searchpathfuncs_t *), void *parm, searchpathfuncs_t *spath)
{
	char cleanpath[MAX_QPATH];
	const char *match;
	char *sep;
	for (; matches; matches = sep)
	{
		if (!strncmp(matches, "file:", 5))
		{
			sep = strchr(matches+5, ':');
			continue;
		}
		sep = strchr(matches, ':');
		if (sep)
		{
			*sep = 0;
			match = FS_GetCleanPath(matches, true, cleanpath, sizeof(cleanpath));
			*sep++ = ':';
		}
		else
			match = FS_GetCleanPath(matches, true, cleanpath, sizeof(cleanpath));

		if (match && *match)
			if (!Sys_EnumerateFiles(syspath, match, func, parm, spath))
				return false;
	}
	return true;
}
searchpathfuncs_t *COM_EnumerateFilesPackage (char *matches, const char *package, unsigned int flags, int (QDECL *func)(const char *, qofs_t, time_t mtime, void *, searchpathfuncs_t*), void *parm)
{	//special version of COM_EnumerateFiles that takes an explicit package name to search inside.
	//additionally accepts multiple patterns (separated by : chsrs)
	searchpathfuncs_t *handle;
	searchpath_t    *search;
	const char *sp;
	qboolean foundpackage = false;
	for (search = com_searchpaths; search ; search = search->next)
	{
		if (package)
		{
			if (flags & WP_FULLPATH)
				sp = search->purepath;
			else
			{
				sp = strchr(search->purepath, '/');
				if (sp && !strchr(++sp, '/'))
					;
				else
					continue;	//ignore packages inside other packages. they're just too weird.
			}
			if (strcmp(package, sp))
				continue;	//ignore this package
		}
		foundpackage = true;

		if (!FS_EnumerateFilesEach(search, search->handle, matches, func, parm))
			break;
	}

	if (!foundpackage && package && (flags&WP_FORCE) && (flags & WP_FULLPATH))
	{	//if we're forcing the package search then be prepared to open the gamedir or gamedir/package that was specified.
		char cleanname[MAX_OSPATH];
		char syspath[MAX_OSPATH];
		char *sl;

		package = FS_GetCleanPath(package, false, cleanname, sizeof(cleanname));
		if (!package)
			return NULL;

		sl = strchr(package, '/');
		if (sl)
		{	//try to open the named package.
			*sl = 0;
			if (strchr(sl+1, '/') || !FS_GamedirIsOkay(package, true))
				return NULL;
			*sl = '/';

			if (com_homepathenabled)
			{	//try the homedir
				Q_snprintfz(syspath, sizeof(syspath), "%s%s", com_homepath, package);
				handle = FS_OpenPackByExtension(VFSOS_Open(syspath, "rb"), NULL, package, package, "");
			}
			else
				handle = NULL;
			if (!handle)
			{	//now go for the basedir to see if ther.
				Q_snprintfz(syspath, sizeof(syspath), "%s%s", com_gamepath, package);
				handle = FS_OpenPackByExtension(VFSOS_Open(syspath, "rb"), NULL, package, package, "");
			}

			if (handle)
				FS_EnumerateFilesEach(NULL, handle, matches, func, parm);
			return handle;	//caller can use this for context, but is expected to tidy it up too.
		}
		else
		{	//we use NULLs for spath context here. caller will need to figure out which basedir to read it from.
			if (!FS_GamedirIsOkay(package, true))
				return NULL;

			if (com_homepathenabled)
			{
				Q_snprintfz(syspath, sizeof(syspath), "%s%s", com_homepath, package);
				FS_EnumerateFilesEachSys(syspath, matches, func, parm, NULL);
			}

			Q_snprintfz(syspath, sizeof(syspath), "%s%s", com_gamepath, package);
			FS_EnumerateFilesEachSys(syspath, matches, func, parm, NULL);
		}
	}
	return NULL;
}

struct fs_enumerate_fileuri_s
{
	int (QDECL *func)(const char *, qofs_t, time_t mtime, void *, searchpathfuncs_t*);
	void *parm;
};
static int QDECL COM_EnumerateFiles_FileURI (const char *name, qofs_t flags, time_t mtime, void *parm, searchpathfuncs_t *spath)
{
	char syspath[MAX_OSPATH];
	struct fs_enumerate_fileuri_s *e = parm;
	size_t nlen = strlen(name)+1;
	if (7+nlen > sizeof(syspath))
		return true;
	memcpy(syspath, "file://", 7);
	memcpy(syspath+7, name, nlen);
	return e->func(syspath, flags, mtime, e->parm, spath);
}

void COM_EnumerateFiles (const char *match, int (QDECL *func)(const char *, qofs_t, time_t mtime, void *, searchpathfuncs_t*), void *parm)
{
	searchpath_t    *search;

	if (!strncmp(match, "file:", 5))
	{
		if (fs_allowfileuri)
		{
			char syspath[MAX_OSPATH];
			struct fs_enumerate_fileuri_s e;
			e.func = func;
			e.parm = parm;
			if (Sys_ResolveFileURL(match, strlen(match), syspath, sizeof(syspath)))
				Sys_EnumerateFiles(NULL, syspath, COM_EnumerateFiles_FileURI, &e, NULL);
		}
		return;
	}

	for (search = com_searchpaths; search ; search = search->next)
	{
		if (FS_MayHold(search, match) && !search->handle->EnumerateFiles(search->handle, match, func, parm))
			break;
	}
}

//scan packages in a reverse order, ie lowest priority first (for less scrolling upwards)
void COM_EnumerateFilesReverse (const char *match, int (QDECL *func)(const char *, qofs_t, time_t mtime, void *, searchpathfuncs_t*), void *parm)
{
	searchpath_t    *search;
	searchpath_t    **rev;
	size_t count;

	if (!strncmp(match, "file:", 5))
	{
		if (fs_allowfileuri)
		{
			char syspath[MAX_OSPATH];
			struct fs_enumerate_fileuri_s e;
			e.func = func;
			e.parm = parm;
			if (Sys_ResolveFileURL(match, strlen(match), syspath, sizeof(syspath)))
				Sys_EnumerateFiles(NULL, syspath, COM_EnumerateFiles_FileURI, &e, NULL);
		}
		return;
	}

	for (search = com_searchpaths, count=0; search ; search = search->next)
		count++;
	rev = BZ_Malloc(sizeof(*rev)*count);
	for (search = com_searchpaths, count=0; search ; search = search->next)
		rev[count++] = search;
	while(count)
	{
		search = rev[--count];
		if (FS_MayHold(search, match) && !search->handle->EnumerateFiles(search->handle, match, func, parm))
			break;
	}
	BZ_Free(rev);
}

void COM_FlushTempoaryPacks(void)	//flush all temporary packages
{
	searchpath_t *sp, **link;

	COM_AssertMainThread("COM_FlushTempoaryPacks");

	if (!com_searchpaths || !fs_thread_mutex)
		return;	//we already shut down...

	COM_WorkerLock();	//make sure no workers are poking files...
	Sys_LockMutex(fs_thread_mutex);

	link = &com_searchpaths;
	while (*link)
	{
		sp = *link;
		if (sp->flags & SPF_TEMPORARY)
		{
			FS_FlushFSHashFull();

			*link = sp->next;
			com_purepaths = NULL;

			sp->handle->ClosePath(sp->handle);
			Z_Free (sp);
		}
		else
			link = &sp->next;
	}
	Sys_UnlockMutex(fs_thread_mutex);
	COM_WorkerUnlock();	//workers can continue now
}

static searchpath_t *FS_MapPackIsActive(searchpathfuncs_t *archive)
{
	searchpath_t *sp;
	Sys_LockMutex(fs_thread_mutex);
	for (sp = com_searchpaths; sp; sp = sp->next)
	{
		if (sp->handle == archive)
			break;
	}
	Sys_UnlockMutex(fs_thread_mutex);
	return sp;
}

static searchpath_t *FS_AddPathHandle(searchpath_t **oldpaths, const char *purepath, const char *probablepath, searchpathfuncs_t *handle, const char *prefix, unsigned int flags, unsigned int loadstuff);
static searchpath_t *FS_AddPathHandleOrigin(searchpath_t **oldpaths, const char *purepath, const char *logicalpath, searchpathfuncs_t *handle, const char *prefix, unsigned int flags, unsigned int loadstuff, enum fs_origin_e kind, quint64_t parentid, unsigned int parentpolicy, const char *name, const char *root);
qboolean FS_LoadMapPackFile (const char *filename, searchpathfuncs_t *archive)
{
	if (!archive)
		return false;
	if (!archive->AddReference)
		return false;	//nope...
	if (FS_MapPackIsActive(archive))
		return false;	//don't do it twice.
	archive->AddReference(archive);
	if (FS_AddPathHandleOrigin(NULL, filename, filename, archive, "", SPF_TEMPORARY, 0, FSORIGIN_MAP, 0, 0, filename, ""))
		return true;
	return false;
}
void FS_CloseMapPackFile (searchpathfuncs_t *archive)
{
	searchpath_t *sp, **link;

	COM_AssertMainThread("FS_CloseMapPackFile");

	COM_WorkerLock();	//make sure no workers are poking files...
	Sys_LockMutex(fs_thread_mutex);

	link = &com_searchpaths;
	while (*link)
	{
		sp = *link;
		if (sp->handle == archive)
		{
			FS_FlushFSHashFull();

			*link = sp->next;
			com_purepaths = NULL; //FIXME...

			sp->handle->ClosePath(sp->handle);
			Z_Free (sp);
			break;
		}
		else
			link = &sp->next;
	}

	Sys_UnlockMutex(fs_thread_mutex);
	COM_WorkerUnlock();	//workers can continue now

	archive->ClosePath(archive);
}

static searchpathfuncs_t *FS_GetOldPath(searchpath_t **oldpaths, const char *dir, unsigned int *keepflags)
{
	searchpath_t *p;
	searchpathfuncs_t *r = NULL;
	*keepflags = 0;
	while(*oldpaths)
	{
		p = *oldpaths;

		if (!Q_strcasecmp(p->logicalpath, dir))
		{
			*keepflags |= p->flags & (SPF_REFERENCED | SPF_UNTRUSTED);
			*oldpaths = p->next;
			r = p->handle;
			Z_Free(p);
			break;
		}

		oldpaths = &(*oldpaths)->next;
	}
	return r;
}

typedef struct {
	searchpathfuncs_t *(QDECL *OpenNew)(vfsfile_t *file, searchpathfuncs_t *parent, const char *filename, const char *desc, const char *prefix);
	searchpath_t **oldpaths;
	const char *parentdesc;
	const char *puredesc;
	unsigned int inheritflags;
	quint64_t parentid;
	unsigned int parentpolicy;
} wildpaks_t;
static void FS_AddSingleDataFile (const char *descriptor, wildpaks_t *param, searchpathfuncs_t *funcs)
{
	vfsfile_t *vfs;
	searchpath_t	*search;
	searchpathfuncs_t	*newpak;
	char			pakfile[MAX_OSPATH];
	char			purefile[MAX_OSPATH];
	flocation_t loc;
	unsigned int keptflags = 0;

	Q_snprintfz (pakfile, sizeof(pakfile), "%s%s", param->parentdesc, descriptor);

	for (search = com_searchpaths; search; search = search->next)
	{
		if (!Q_strcasecmp(search->logicalpath, pakfile))	//assumption: first member of structure is a char array
			return; //already loaded (base paths?)
	}

	newpak = FS_GetOldPath(param->oldpaths, pakfile, &keptflags);
	if (!newpak)
	{
		if (param->OpenNew == VFSOS_OpenPath)
		{
			vfs = NULL;
		}
		else
		{
			fs_finds++;
			if (!funcs->FindFile(funcs, &loc, descriptor, NULL))
				return;	//not found..
			vfs = funcs->OpenVFS(funcs, &loc, "rb");
			if (!vfs)
				return;
		}
		newpak = param->OpenNew (vfs, funcs, descriptor, pakfile, "");
		if (!newpak)
		{
			VFS_CLOSE(vfs);
			return;
		}
	}

	Q_snprintfz (pakfile, sizeof(pakfile), "%s%s", param->parentdesc, descriptor);
	if (*param->puredesc)
		snprintf (purefile, sizeof(purefile), "%s/%s", param->puredesc, descriptor);
	else
		Q_strncpyz(purefile, descriptor, sizeof(purefile));
	FS_AddPathHandleOrigin(param->oldpaths, purefile, pakfile, newpak, "", ((!Q_strncasecmp(descriptor, "pak", 3))?SPF_COPYPROTECTED:0)|keptflags|param->inheritflags, (unsigned int)-1,
		(param->OpenNew == VFSOS_OpenPath)?FSORIGIN_DIRECTORY:FSORIGIN_MEMBER,
		(param->OpenNew == VFSOS_OpenPath)?0:param->parentid,
		(param->OpenNew == VFSOS_OpenPath)?0:param->parentpolicy,
		(param->OpenNew == VFSOS_OpenPath)?pakfile:descriptor, "");
}
typedef struct
{
	//name table, to avoid too many reallocs
	char *names;
	size_t numnames;
	size_t maxnames;

	//file table, again to avoid excess reallocs
	struct wilddatafile_s
	{
		size_t nameofs;
		size_t size;
		time_t mtime;
		searchpathfuncs_t *source;
	} *files;
	size_t numfiles;
	size_t maxfiles;
} filelist_t;
static int QDECL FS_FindWildDataFiles (const char *descriptor, qofs_t size, time_t mtime, void *vparam, searchpathfuncs_t *funcs)
{
	filelist_t *list = vparam;
	size_t name = list->numnames;
	size_t file = list->numfiles;

	size_t dlen = strlen(descriptor);

	if (list->numnames + dlen+1 > list->maxnames)
		Z_ReallocElements((void**)&list->names, &list->maxnames, list->numnames+dlen+1+8192, sizeof(*list->names));
	strcpy(list->names + name, descriptor);
	list->numnames += dlen+1;

	if (list->numfiles + 1 > list->maxfiles)
		Z_ReallocElements((void**)&list->files, &list->maxfiles, list->numfiles+1+128, sizeof(*list->files));
	list->files[file].nameofs = name;
	list->files[file].size = size;
	list->files[file].mtime = mtime;
	list->files[file].source = funcs;
	list->numfiles += 1;

	return true;	//keep looking for more
}
static const char *qsortsucks;
static int QDECL FS_SortWildDataFiles(const void *va, const void *vb)
{
	const struct wilddatafile_s *a=va, *b=vb;
	const char *na=qsortsucks+a->nameofs, *nb=qsortsucks+b->nameofs;

	//sort by modification time...
	if (a->mtime != b->mtime && a->mtime && b->mtime && !dpcompat_ignoremodificationtimes.ival)
		return a->mtime > b->mtime;

	//then fall back and sort by name
	return Q_strcasecmp(na, nb);
}
static void FS_LoadWildDataFiles (filelist_t *list, wildpaks_t *wp)
{
	size_t f;
	//sort them
	qsortsucks = list->names;
	qsort(list->files, list->numfiles, sizeof(*list->files), FS_SortWildDataFiles);
	qsortsucks = NULL;

	for (f = 0; f < list->numfiles; f++)
		FS_AddSingleDataFile(list->names+list->files[f].nameofs, wp, list->files[f].source);
	list->numfiles = list->numnames = 0;

	Z_Free(list->files);
	list->files = NULL;
	Z_Free(list->names);
	list->names = NULL;
	list->maxfiles = list->maxnames = 0;
}

searchpathfuncs_t *FS_OpenPackByExtension(vfsfile_t *f, searchpathfuncs_t *parent, const char *filename, const char *pakname, const char *pakpathprefix)
{
	searchpathfuncs_t *pak;
	int j;
	char ext[8];
	if (!f)
		return NULL;
	COM_FileExtension(pakname, ext, sizeof(ext));
	for (j = 0; j < sizeof(searchpathformats)/sizeof(searchpathformats[0]); j++)
	{
		if (!searchpathformats[j].extension || !searchpathformats[j].OpenNew)
			continue;
		if (!Q_strcasecmp(ext, searchpathformats[j].extension))
		{
			pak = searchpathformats[j].OpenNew(f, parent, filename, pakname, pakpathprefix);
			if (pak)
				return pak;
			Con_Printf("Unable to open %s - corrupt?\n", pakname);
			break;
		}
	}

	VFS_CLOSE(f);
	return NULL;
}

//
void FS_AddHashedPackage(searchpath_t **oldpaths, const char *parentpath, const char *logicalpaths, searchpath_t *search, unsigned int loadstuff, const char *pakpath, const char *qhash, const char *pakprefix, unsigned int packflags)
{
	searchpathfuncs_t	*handle;
	searchpath_t *oldp;
	char pname[MAX_OSPATH];
	char lname[MAX_OSPATH];
	char lname2[MAX_OSPATH];
	unsigned int	keptflags;
	flocation_t loc;
	int fmt;
	char ext[8];
	int ptlen = strlen(parentpath);

	COM_FileExtension(pakpath, ext, sizeof(ext));

	//figure out which file format its meant to be.
	for (fmt = 0; fmt < sizeof(searchpathformats)/sizeof(searchpathformats[0]); fmt++)
	{
		if (!searchpathformats[fmt].extension || !searchpathformats[fmt].OpenNew)// || !searchpathformats[i].loadscan)
			continue;
		if ((loadstuff & (1<<fmt)) && !Q_strcasecmp(ext, searchpathformats[fmt].extension))
		{
			//figure out the logical path names
			if (!FS_GenCachedPakName(pakpath, qhash, pname, sizeof(pname)))
				return;	//file name was invalid, panic.
			if (!search)
			{
				FS_SystemPath(pname, FS_ROOT, lname, sizeof(lname));
				FS_SystemPath(pakpath, FS_ROOT, lname2, sizeof(lname2));
			}
			else
			{
				snprintf (lname, sizeof(lname), "%s%s", logicalpaths, pname+ptlen+1);
				snprintf (lname2, sizeof(lname), "%s%s", logicalpaths, pakpath+ptlen+1);
			}

			//see if we already added it
			for (oldp = com_searchpaths; oldp; oldp = oldp->next)
			{
				if (strcmp(oldp->prefix, pakprefix?pakprefix:""))	//probably will only happen from typos, but should be correct.
					continue;
				if (!Q_strcasecmp(oldp->purepath, pakpath))
					break;
				if (!Q_strcasecmp(oldp->logicalpath, lname))
					break;
				if (!Q_strcasecmp(oldp->logicalpath, lname2))
					break;
			}
			if (!oldp)
			{
				//see if we can get an old archive handle from before whatever fs_restart
				handle = FS_GetOldPath(oldpaths, lname2, &keptflags);
				if (handle)
					snprintf (lname, sizeof(lname), "%s", lname2);
				else
				{
					handle = FS_GetOldPath(oldpaths, lname, &keptflags);

					//seems new, load it.
					if (!handle)
					{
						vfsfile_t *vfs = NULL;
						if (search)
						{
							if (search->handle->FindFile(search->handle, &loc, pakpath+ptlen+1, NULL))
							{
								vfs = search->handle->OpenVFS(search->handle, &loc, "rb");
								snprintf (lname, sizeof(lname), "%s", lname2);
							}
							else if (search->handle->FindFile(search->handle, &loc, pname+ptlen+1, NULL))
								vfs = search->handle->OpenVFS(search->handle, &loc, "rb");
						}
						else
						{
							vfs = FS_OpenVFS(pakpath, "rb", FS_ROOT);
							if (vfs)
								snprintf (lname, sizeof(lname), "%s", lname2);
							else
								vfs = FS_OpenVFS(pname, "rb", FS_ROOT);
						}

						if (vfs)
							handle = searchpathformats[fmt].OpenNew (vfs, search?search->handle:NULL, pakpath, lname, pakprefix?pakprefix:"");
						if (!handle && vfs)
							VFS_CLOSE(vfs);	//erk
					}
				}

				//insert it into our path lists.
				if (handle && qhash)
				{
					int truecrc = handle->GeneratePureCRC(handle, NULL);
					if (truecrc != (int)strtoul(qhash, NULL, 0))
					{
						if (pakprefix && *pakprefix)
							Con_Printf(CON_ERROR "File \"%s\" [prefix %s] has hash %#x (required: %s). Please delete it or move it away\n", lname, pakprefix, truecrc, qhash);
						else
							Con_Printf(CON_ERROR "File \"%s\" has hash %#x (required: %s). Please delete it or move it away\n", lname, truecrc, qhash);
						handle->ClosePath(handle);
						handle = NULL;
					}
				}
				if (handle)
					FS_AddPathHandleOrigin(oldpaths, pakpath, lname, handle, pakprefix, packflags|keptflags, (unsigned int)-1,
						search?FSORIGIN_MEMBER:FSORIGIN_OSFILE, search?search->origin_id:0, FS_TASParentPolicy(search),
						search?(!strcmp(lname,lname2)?pakpath+ptlen+1:pname+ptlen+1):lname, "");
			}
			return;
		}
	}
}

static void FS_AddManifestPackages(searchpath_t **oldpaths, const char *purepath, const char *logicalpaths, searchpath_t *search, unsigned int loadstuff)
{
#ifndef PACKAGEMANAGER
	int				i;

	int ptlen, palen;
	ptlen = strlen(purepath);
	for (i = 0; i < sizeof(fs_manifest->package) / sizeof(fs_manifest->package[0]); i++)
	{
		char qhash[16];
		if (!fs_manifest->package[i].path)
			continue;

		palen = strlen(fs_manifest->package[i].path);
		if (palen > ptlen && (fs_manifest->package[i].path[ptlen] == '/' || fs_manifest->package[i].path[ptlen] == '\\' )&& !strncmp(purepath, fs_manifest->package[i].path, ptlen))
		{
			Q_snprintfz(qhash, sizeof(qhash), "%#x", fs_manifest->package[i].crc);
			FS_AddHashedPackage(oldpaths,purepath,logicalpaths,search,loadstuff, fs_manifest->package[i].path,fs_manifest->package[i].crcknown?qhash:NULL,fs_manifest->package[i].prefix, SPF_COPYPROTECTED|
#ifdef FTE_TARGET_WEB
					0	//web targets consider manifest packages as trusted, because they're about as trusted as the engine/html that goes with it.
#else
					(fs_manifest->security==MANIFEST_SECURITY_NOT?SPF_UNTRUSTED:0)
#endif
					);
		}
	}
#endif
}

static void FS_AddDownloadManifestPackages(searchpath_t **oldpaths, unsigned int loadstuff)//, const char *purepath, searchpath_t *search, const char *extension, searchpathfuncs_t *(QDECL *OpenNew)(vfsfile_t *file, const char *desc))
{
	char logicalroot[MAX_OSPATH];
	FS_SystemPath("downloads/", FS_ROOT, logicalroot, sizeof(logicalroot));

	FS_AddManifestPackages(oldpaths, "downloads", logicalroot, NULL, loadstuff);
}

static void FS_AddDataFiles(searchpath_t **oldpaths, const char *purepath, const char *logicalpath, searchpath_t *search, unsigned int pflags, unsigned int loadstuff)
{
	//search is the parent
	int				i, j;
	searchpath_t	*existing;
	searchpathfuncs_t	*handle;
	char			pakfile[MAX_OSPATH];
	char			logicalpaths[MAX_OSPATH];	//with a slash
	char			purefile[MAX_OSPATH];
	char			logicalfile[MAX_OSPATH*2];
	unsigned int	keptflags;
	vfsfile_t *vfs;
	flocation_t loc;
	wildpaks_t wp;
	filelist_t list = {0};
	qboolean qshack = (pflags&SPF_QSHACK);
	pflags &= ~SPF_QSHACK;

	Q_strncpyz(logicalpaths, logicalpath, sizeof(logicalpaths));
	FS_CleanDir(logicalpaths, sizeof(logicalpaths));
	wp.parentdesc = logicalpaths;
	wp.puredesc = purepath;
	wp.oldpaths = oldpaths;
	wp.inheritflags = pflags;
	wp.parentid = search->origin_id;
	wp.parentpolicy = FS_TASParentPolicy(search);

	//read pak.lst to get some sort of official ordering of pak files
	if (search->handle->FindFile(search->handle, &loc, "pak.lst", NULL) == FF_FOUND)
	{
		char filename[MAX_QPATH];
		char *buffer = BZ_Malloc(loc.len+1);
		char *names = buffer;
		search->handle->ReadFile(search->handle, &loc, buffer);
		buffer[loc.len] = 0;
		
		while (names && *names)
		{
			names = COM_ParseOut(names, filename, sizeof(filename));
			if (*filename)
			{
				char extension[MAX_QPATH];
				COM_FileExtension(filename, extension, sizeof(extension));

				//I dislike that this is tied to extensions, but whatever.
				for (j = 0; j < sizeof(searchpathformats)/sizeof(searchpathformats[0]); j++)
				{
					if (!searchpathformats[j].extension || !searchpathformats[j].OpenNew || !searchpathformats[j].loadscan)
						continue;
					if (!Q_strcasecmp(extension, searchpathformats[j].extension))
					{
						if (loadstuff & (1<<j))
						{
							wp.OpenNew = searchpathformats[j].OpenNew;
							FS_AddSingleDataFile(filename, &wp, search->handle);
						}
						break;
					}
				}
			}
		}
		BZ_Free(buffer);
	}

#ifdef PACKAGEMANAGER
	PM_LoadPackages(oldpaths, purepath, logicalpaths, search, loadstuff, 0x80000000, -1);
#endif

	for (j = 0; j < sizeof(searchpathformats)/sizeof(searchpathformats[0]); j++)
	{
		if (!searchpathformats[j].extension || !searchpathformats[j].OpenNew || !searchpathformats[j].loadscan)
			continue;
		if (loadstuff & (1<<j))
		{
			qboolean okay = true;
			const char *extension = searchpathformats[j].extension;

			//first load all the numbered pak files
			for (i=0 ; okay ; i++)
			{
				snprintf (pakfile, sizeof(pakfile), "pak%i.%s", i, extension);
				fs_finds++;
				if (search->handle->FindFile(search->handle, &loc, pakfile, NULL))
				{
					snprintf (logicalfile, sizeof(logicalfile), "%spak%i.%s", logicalpaths, i, extension);
					snprintf (purefile, sizeof(purefile), "%s/pak%i.%s", purepath, i, extension);

					for (existing = com_searchpaths; existing; existing = existing->next)
					{
						if (!Q_strcasecmp(existing->logicalpath, logicalfile))	//assumption: first member of structure is a char array
							break; //already loaded (base paths?)
					}
					if (!existing)
					{
						handle = FS_GetOldPath(oldpaths, logicalfile, &keptflags);
						if (!handle)
						{
							vfs = search->handle->OpenVFS(search->handle, &loc, "rb");
							if (!vfs)
								break;
							handle = searchpathformats[j].OpenNew (vfs, search->handle, pakfile, logicalfile, "");
							if (!handle)
								break;
						}
						FS_AddPathHandleOrigin(oldpaths, purefile, logicalfile, handle, "", SPF_COPYPROTECTED|pflags|keptflags, (unsigned int)-1, FSORIGIN_MEMBER, search->origin_id, FS_TASParentPolicy(search), pakfile, "");
					}
				}
				else
					okay = false;

				if (i == 0 && qshack)
				{
					snprintf (pakfile, sizeof(pakfile), "quakespasm.%s", extension);
					handle = FS_GetOldPath(oldpaths, logicalfile, &keptflags);
					if (!handle)
						handle = FS_OpenPackByExtension(VFSOS_Open(pakfile, "rb"), NULL, pakfile, pakfile, "");
					if (handle)	//logically should have SPF_EXPLICIT set, but that would give it a worse gamedir depth
						FS_AddPathHandle(oldpaths, "", pakfile, handle, "", SPF_COPYPROTECTED|SPF_PRIVATE, (unsigned int)-1);
				}
			}
		}
	}

	//now load ones from the manifest
	FS_AddManifestPackages(oldpaths, purepath, logicalpaths, search, loadstuff);

#ifdef PACKAGEMANAGER
	PM_LoadPackages(oldpaths, purepath, logicalpaths, search, loadstuff, 0x0, 1000-1);
#endif

	//now load the random ones
	for (j = 0; j < sizeof(searchpathformats)/sizeof(searchpathformats[0]); j++)
	{
		if (!searchpathformats[j].extension || !searchpathformats[j].OpenNew || !searchpathformats[j].loadscan)
			continue;
		if (loadstuff & (1<<j))
		{
			const char *extension = searchpathformats[j].extension;
			wp.OpenNew = searchpathformats[j].OpenNew;

			Q_snprintfz (pakfile, sizeof(pakfile), "*.%s", extension);
			search->handle->EnumerateFiles(search->handle, pakfile, FS_FindWildDataFiles, &list);
			FS_LoadWildDataFiles(&list, &wp);
		}
	}

#ifdef PACKAGEMANAGER
	PM_LoadPackages(oldpaths, purepath, logicalpaths, search, loadstuff, 1000, 0x7ffffffe);
#endif
}

static searchpath_t *FS_AddPathHandle(searchpath_t **oldpaths, const char *purepath, const char *logicalpath, searchpathfuncs_t *handle, const char *prefix, unsigned int flags, unsigned int loadstuff)
{
	return FS_AddPathHandleOrigin(oldpaths, purepath, logicalpath, handle, prefix, flags, loadstuff, FSORIGIN_OPAQUE, 0, 0, "", "");
}
static searchpath_t *FS_AddPathHandleOrigin(searchpath_t **oldpaths, const char *purepath, const char *logicalpath, searchpathfuncs_t *handle, const char *prefix, unsigned int flags, unsigned int loadstuff, enum fs_origin_e kind, quint64_t parentid, unsigned int parentpolicy, const char *name, const char *root)
{
	searchpath_t *search, **link;

	if (!handle)
	{
		Con_Printf("COM_AddPathHandle: not a valid handle (%s)\n", logicalpath);
		return NULL;
	}

	if (handle->fsver != FSVER)
	{
		Con_Printf("%s: file system driver is outdated (%u should be %u)\n", logicalpath, handle->fsver, FSVER);
		handle->ClosePath(handle);
		return NULL;
	}

	search = (searchpath_t*)Z_Malloc (sizeof(searchpath_t));
	search->handle = handle;
	search->origin_id = (fs_origin_counter == (quint64_t)-1)?0:++fs_origin_counter;
	search->origin_parent_id = 0;
	search->origin_kind = FSORIGIN_OPAQUE;
	*search->origin_name = *search->origin_root = 0;
	// Set provenance before recursively constructing child providers.
	if (strlen(name) < sizeof(search->origin_name) && strlen(root) < sizeof(search->origin_root))
	{
		search->origin_parent_id = parentid;
		search->origin_kind = kind;
		Q_strncpyz(search->origin_name, name, sizeof(search->origin_name));
		Q_strncpyz(search->origin_root, root, sizeof(search->origin_root));
	}
	FS_TASPolicyConstructor(search, parentpolicy);
	Q_strncpyz(search->purepath, purepath, sizeof(search->purepath));
	Q_strncpyz(search->logicalpath, logicalpath, sizeof(search->logicalpath));
	if (prefix && *prefix)
	{
		Q_strncpyz(search->prefix, prefix, sizeof(search->prefix));
		flags |= SPF_COPYPROTECTED; //don't do downloading weirdness when there's weird prefix shenanegans going on.
	}
	search->flags = flags;

	search->crc_check = 0;
	search->crc_seed = ~fs_pureseed;
	search->crc_reply = 0;
	if (search->handle->GeneratePureCRC)
	{
		search->crc_check = search->handle->GeneratePureCRC(search->handle, NULL);
		if (flags & SPF_SERVER)
		{
			search->crc_seed = fs_pureseed;
			search->crc_reply = search->handle->GeneratePureCRC(search->handle, &search->crc_seed);
		}
	}

	flags &= ~SPF_WRITABLE;

	//temp packages also do not nest
	if (!(flags & SPF_TEMPORARY))
		FS_AddDataFiles(oldpaths, purepath, logicalpath, search, flags&(SPF_COPYPROTECTED|SPF_UNTRUSTED|SPF_TEMPORARY|SPF_SERVER|SPF_PRIVATE|SPF_QSHACK|SPF_VIRTUAL|SPF_ADDON), loadstuff);	//nettest (P8): propagate SPF_ADDON so an addon's sub-packages (wads/iwds/vpks) also mount at LOW priority, not high

	search->nextpure = (void*)0x1;	//mark as not linked

	if (flags & (SPF_TEMPORARY|SPF_SERVER|SPF_ADDON))	//nettest: SPF_ADDON also appends at the tail (lowest priority)
	{
		int depth = 1;
		searchpath_t *s;
		//add at end. pureness will reorder if needed.
		//FTESurf Patch 889: but above the stand-in packs, unless this is one.
		qboolean standin = FS_IsStandInPack(logicalpath, flags);
		link = &com_searchpaths;
		while(*link && (standin || !FS_IsStandInPack((*link)->logicalpath, (*link)->flags)))
		{
			link = &(*link)->next;
		}

		if (com_purepaths)
		{	//go for the pure paths first.
			for (s = com_purepaths; s; s = s->nextpure)
				depth++;
		}
		if (fs_puremode < 2)
		{
			for (s = com_searchpaths ; s ; s = s->next)
				depth++;
		}
		if (standin)
			depth += FS_STANDIN_DEPTH;	//P889: see FS_HashDepth
		search->next = *link;	//P889: non-NULL only above a stand-in
		*link = search;

		/* ftesurf (P196): do not write into the name hash while it is known to be stale.

		This is the only place in the engine that inserts into filesystemhash INCREMENTALLY
		(FS_AddFileHash, by FS_HashPath), and it only fires for
		SPF_TEMPORARY/SPF_SERVER/SPF_ADDON paths -- every other mount takes the else branch
		below and just sets com_fschanged for a later rebuild.

		com_fschanged does not mean "the hash is out of date".  It means "a searchpath has
		been ClosePath'd and Z_Free'd, and its fsbucket_t's are STILL LINKED in
		filesystemhash".  FS_FlushFSHashFull (fs.c:2316) says so in its own comment: it sets
		the flag and deliberately does nothing else, because really flushing would need a
		sync with every worker thread.  COM_FlushTempoaryPacks calls it on every map change
		as it frees the previous map's embedded pakfile.

		So while com_fschanged is set, that table contains dangling pointers, and
		FS_AddFileHash's very first act is FS_HashFind -- which walks the
		bucket chain dereferencing ->key.string.  at the time filesystemhash had only
		1024 buckets, so with 232k files indexed the average chain was ~227 entries long
		and a single lookup was near-certain to reach a freed one.

		Every READER of the hash already honours the flag: FS_FLocateFile:2375 will not use
		the fast path without it, and FS_RebuildFSHash_Update returns immediately.  This
		writer did not, and that asymmetry is the whole bug.  It is the Patch 27
		dangling-bucket signature, and the comment at fs.c:6032 describes this exact crash --
		that fix moved a FS_FlushFSHashReally to just above FS_RemountAddons, but the
		<gamedir>/downloads mount at :5786 and the P186 <gamedir>/cache mount at :5827 both
		run EARLIER in the same reload and were left on the wrong side of it.

		Reproduced, symbolised and controlled rather than reasoned about; see the P196 entry
		in ENGINE_PATCHES.md for the stack and the arms.

		Skipping the insert costs nothing.  With com_fschanged set, FS_FLocateFile is doing
		linear walks anyway, so the new path is still found, and the next COM_FlushFSCache /
		FS_RehashIfStale rebuilds the whole table including it.  It is in fact strictly
		cheaper: FS_AutoMountForMap mounts a 147k-entry pack immediately before
		sv_ccmds.c:1028 rebuilds the hash from scratch, so that incremental insert was always
		thrown away.  The else arm keeps the flag set for exactly the same reason the other
		branch sets it. */
		if (filesystemhash.numbuckets && !com_fschanged)
			FS_HashPath(search, depth);
		else
			com_fschanged = true;
	}
	else
	{
		search->next = com_searchpaths;
		com_searchpaths = search;

		com_fschanged = true;	//depth values are screwy
	}
	fs_listgen++;

	return search;
}

static void COM_RefreshFSCache_f(void)
{
	com_fschanged=true;
	fs_listgen++;
}

/*FTESurf Patch 846: changes whenever the set of map files may have: a hash rebuild (which is
  also where PollChanges' external changes land), a file under maps/ written or removed, a
  path mounted, a full flush. Equality says nothing changed that this engine has noticed; a
  file another program drops in shows after the next rebuild.*/
unsigned int FS_ListGeneration(void)
{
	return fs_listgen + fs_restarts;
}

extern cvar_t fs_loadstats;

//optionally purges the cache and rebuilds it
void COM_FlushFSCache(qboolean purge, qboolean domutex)
{
	searchpath_t *search;
	double started = Sys_DoubleTime(), polled;
	double rebuild_seconds = fs_hash_rebuild_seconds;
	unsigned int rebuilds = fs_hash_rebuilds;
	int polls = 0;
	if (com_fs_cache.ival && com_fs_cache.ival != 2)
	{
		for (search = com_searchpaths ; search ; search = search->next)
		{
			if (search->handle->PollChanges)
			{
				polls++;
				com_fschanged |= search->handle->PollChanges(search->handle);
			}
		}
	}

	polled = Sys_DoubleTime();
#ifdef FTE_TARGET_WEB
	//web target doesn't support filesystem enumeration, so make sure the cache is kept invalid and disabled.
	com_fschanged = true;
#else
	if (com_fs_cache.ival && com_fschanged)
	{
		//rebuild it if needed
		FS_RebuildFSHash(domutex);
	}
#endif
	//Includes the early SV_Map_f flush, before the spawn-load bracket exists.
	if (fs_loadstats.ival)
		Con_Printf("fs: flush %.1fms | poll %.1fms (%i paths) | rehash %.1fms (%u rebuilds, %u buckets)\n",
			(Sys_DoubleTime()-started)*1000, (polled-started)*1000, polls,
			(fs_hash_rebuild_seconds-rebuild_seconds)*1000, fs_hash_rebuilds-rebuilds, filesystemhash.numbuckets);
}

/*
ftesurf (P180): what a map load actually costs the filesystem.

Nobody had ever measured this, and the guesses in ftesurf/fs_addons.txt were wrong
twice over.  The number that matters is not "how many archives are mounted" but
"how many times did FS_FLocateFile have to fall out of the hash and walk every file
in every one of them", because that is the term that is quadratic in mount count.

fs_finds already counts exactly that (it is incremented at each FindFile call site),
and com_fschanged already says whether the hashed fast path at FS_FLocateFile was
even eligible.  Both were right here the whole time; neither was ever printed
outside a Con_DPrintf.  So this is a bracket, not a new mechanism.

Deliberately Con_Printf and defaulted on: flush and coarse phase lines expose
early polling/rebuild work as well as the existing spawn-load total. The early
flush precedes that total; phase lines partition it rather than add to it.
*/
cvar_t fs_maploadhash = CVARFD("fs_maploadhash", "1", CVAR_ARCHIVE, "Faster file lookups while loading maps. 1 on, 0 off (only useful for testing).");
cvar_t fs_loadstats = CVARFD("fs_loadstats", "1", CVAR_ARCHIVE, "Debug: print file system and map load timings. 1 on, 0 off.");
static int		fs_ls_finds;
static double	fs_ls_start, fs_ls_phase;
static unsigned int fs_ls_rebuilds;
static double fs_ls_rebuild_seconds;
static qboolean	fs_ls_open;

/*
ftesurf (P180): repair the name hash, without asking the OS anything.

COM_FlushFSCache is the wrong tool for this: before it looks at com_fschanged it
walks every searchpath calling PollChanges, and a single directory reporting an
external change forces a full O(total files) rebuild that was not otherwise needed.
Measured cost of that on a map whose hash was already valid: +1.5s.

We are not looking for external edits here.  We know exactly what went stale --
COM_FlushTempoaryPacks just freed the previous map's buckets out from under the
hash -- so the only question worth asking is whether the flag is set.
*/
void FS_RehashIfStale(void)
{
#ifndef FTE_TARGET_WEB
	if (com_fs_cache.ival && com_fschanged)
		FS_RebuildFSHash(true);
#endif
}

void FS_LoadStats_Begin(void)
{
	fs_ls_finds = fs_finds;
	fs_ls_start = fs_ls_phase = Sys_DoubleTime();
	fs_ls_rebuilds = fs_hash_rebuilds;
	fs_ls_rebuild_seconds = fs_hash_rebuild_seconds;
	fs_ls_open = true;
}

void FS_LoadStats_Phase(const char *phase)
{
	double now;
	if (!fs_ls_open)
		return;
	now = Sys_DoubleTime();
	if (fs_loadstats.ival)
		Con_Printf("fs: phase %s %.1fms | rehash %.1fms (%u rebuilds)\n", phase,
			(now-fs_ls_phase)*1000, (fs_hash_rebuild_seconds-fs_ls_rebuild_seconds)*1000,
			fs_hash_rebuilds-fs_ls_rebuilds);
	fs_ls_phase = now;
	fs_ls_rebuilds = fs_hash_rebuilds;
	fs_ls_rebuild_seconds = fs_hash_rebuild_seconds;
}

void FS_LoadStats_End(const char *what)
{
	searchpath_t *sp;
	int paths = 0;

	if (!fs_ls_open)
		return;		//never begun, or already reported
	fs_ls_open = false;
	if (!fs_loadstats.ival)
		return;

	for (sp = com_searchpaths; sp; sp = sp->next)
		paths++;

	Con_Printf("fs: %s in %.0fms | %i lookups missed the hash | %i searchpaths, %i files indexed | hash %s\n",
		what?what:"load",
		(Sys_DoubleTime() - fs_ls_start) * 1000.0,
		fs_finds - fs_ls_finds,
		paths, fs_hash_files,
		com_fschanged?"STALE (every lookup is a linear scan)":"valid");
}

/*since should start as 0, otherwise this can be used to poll*/
qboolean FS_Restarted(unsigned int *since)
{
	if (*since < fs_restarts)
	{
		*since = fs_restarts;
		return true;
	}
	return false;
}

#ifdef __WIN32	//already assumed to be case insensitive. let the OS keep fixing up the paths itself.
static qboolean FS_FixupFileCase(char *out, size_t outsize, const char *basedir, const char *entry, qboolean isdir)
{
	return Q_snprintfz(out, outsize, "%s%s", basedir, entry) < outsize;
}
#else
struct fixupcase_s
{
	char *out;
	size_t outsize;
	const char *match;
	size_t matchlen;
	qboolean isdir;	//directory results have a trailing /
};
static int FS_FixupFileCaseResult(const char *name, qofs_t sz, time_t modtime, void *vparm, searchpathfuncs_t *spath)
{
	struct fixupcase_s *parm = vparm;
	if (strlen(name) != parm->matchlen+parm->isdir)
		return true;
	if (parm->isdir && name[parm->matchlen] != '/')
		return true;
	if (Q_strncasecmp(name, parm->match, parm->matchlen))
		return true;
	memcpy(parm->out, name, parm->matchlen);
	return !!Q_strncmp(name, parm->match, parm->matchlen);	//stop if we find the exact path case. otherwise keep looking
}
//like snprintf("%s%s") but fixes up 'gamedir' case to a real file
static qboolean FS_FixupFileCase(char *out, size_t outsize, const char *basedir, const char *entry, qboolean isdir)
{
	char *s;
	struct fixupcase_s parm = {out+strlen(basedir), outsize-strlen(basedir), entry, strlen(entry), isdir};
	if (Q_snprintfz(out, outsize, "%s%s", basedir, entry) >= outsize || outsize < strlen(basedir)+1 || parm.outsize < parm.matchlen+1)
		return false;	//over sized?...
	if (strchr(entry, '/')) for(;;)
	{
		parm.match = entry;
		s = strchr(entry, '/');
		if (s)
		{
			parm.isdir = true;
			parm.matchlen = s-entry;
			Sys_EnumerateFiles(basedir, "*", FS_FixupFileCaseResult, &parm, NULL);
			parm.out += parm.matchlen+1;
			parm.outsize -= parm.matchlen+1;
			entry += (s-entry)+1;
		}
		else
		{
			parm.isdir = isdir;
			parm.matchlen = strlen(entry);
			parm.out[-1] = 0;
			Sys_EnumerateFiles(out, "*", FS_FixupFileCaseResult, &parm, NULL);
			parm.out[-1] = '/';
			break;
		}
	}
	else
		Sys_EnumerateFiles(basedir, "*", FS_FixupFileCaseResult, &parm, NULL);
	return true;
}
#endif

/*
================
FS_AddGameDirectory

Sets com_gamedir, adds the directory to the head of the path,
then loads and adds pak1.pak pak2.pak ...
================
*/
static searchpath_t *FS_AddSingleGameDirectory (searchpath_t **oldpaths, const char *puredir, const char *dir, unsigned int loadstuff, unsigned int flags)
{
	unsigned int	keptflags;
	searchpath_t	*search;

	char			*p;
	void			*handle;

	fs_restarts++;

	for (search = com_searchpaths; search; search = search->next)
	{
		if (!Q_strcasecmp(search->logicalpath, dir))
		{
			search->flags |= flags & SPF_WRITABLE;
			return search; //already loaded (base paths?)
		}
	}

	if (!(flags & SPF_PRIVATE))
	{
		if ((p = strrchr(dir, '/')) != NULL)
			Q_strncpyz(pubgamedirfile, ++p, sizeof(pubgamedirfile));
		else
			Q_strncpyz(pubgamedirfile, dir, sizeof(pubgamedirfile));
	}
	if ((p = strrchr(dir, '/')) != NULL)
		Q_strncpyz(gamedirfile, ++p, sizeof(gamedirfile));
	else
		Q_strncpyz(gamedirfile, dir, sizeof(gamedirfile));

//
// add the directory to the search path
//
	handle = FS_GetOldPath(oldpaths, dir, &keptflags);
	if (!handle)
		handle = VFSOS_OpenPath(NULL, NULL, dir, dir, "");

	return FS_AddPathHandleOrigin(oldpaths, puredir, dir, handle, "", flags|keptflags|SPF_ISDIR, loadstuff, FSORIGIN_DIRECTORY, 0, 0, dir, "");
}
static void FS_AddGameDirectory (searchpath_t **oldpaths, const char *puredir, unsigned int loadstuff, unsigned int flags)
{
	char syspath[MAX_OSPATH];
	if (FS_FixupFileCase(syspath, sizeof(syspath),  com_gamepath, puredir, true))
		gameonly_gamedir = FS_AddSingleGameDirectory(oldpaths, puredir, syspath, loadstuff, flags&~(com_homepathenabled?SPF_WRITABLE:0u));
	else
		gameonly_gamedir = NULL;
	if (com_homepathenabled && FS_FixupFileCase(syspath, sizeof(syspath), com_homepath, puredir, true))
		gameonly_homedir = FS_AddSingleGameDirectory(oldpaths, puredir, syspath, loadstuff, flags);
	else
		gameonly_homedir = NULL;
}

//if syspath, something like c:\quake\baseq2
//otherwise just baseq2. beware of dupes.
searchpathfuncs_t *COM_IteratePaths (void **iterator, char *pathbuffer, int pathbuffersize, char *dirname, int dirnamesize)
{
	searchpath_t	*s;
	void			*prev;

	prev = NULL;
	for (s=com_searchpaths ; s ; s=s->next)
	{
		if (!(s->flags & SPF_EXPLICIT))
			continue;

		if (*iterator == prev)
		{
			*iterator = s->handle;
			if (!strchr(s->purepath, '/'))
			{
				if (pathbuffer)
				{
					Q_strncpyz(pathbuffer, s->logicalpath, pathbuffersize-1);
					FS_CleanDir(pathbuffer, pathbuffersize);
				}
				if (dirname)
				{
					Q_strncpyz(dirname, s->purepath, dirnamesize-1);
				}
				return s->handle;
			}
		}
		prev = s->handle;
	}

	*iterator = NULL;
	if (pathbuffer)
		*pathbuffer = 0;
	if (dirname)
		*dirname = 0;
	return NULL;
}

char *FS_GetGamedir(qboolean publicpathonly)
{
	if (publicpathonly)
		return pubgamedirfile;
	else
		return gamedirfile;
}

//FTESurf P1593: this install's basegame (its manifest's spelling) when dir is any spelling of either
//name and the base is one of them, else NULL. A copy: COM_Gamedir may free the manifest it came from.
const char *FS_GamedirAlias(const char *dir)
{
	static char base[MAX_QPATH];
	const char *b = FS_GamedirIsIdentity(dir)?FS_Manifest_IdentityBase(fs_manifest):NULL;
	if (!b)
		return NULL;
	Q_strncpyz(base, b, sizeof(base));
	return base;
}

//FTESurf P1593: true when this install's base is ftesurf or worldofsurf; the stricter rules apply only then.
qboolean FS_GamedirIdentityInstall(void)
{
	return FS_Manifest_IdentityBase(fs_manifest) != NULL;
}

//FTESurf P1593: the wire spelling of a local gamedir: `ftesurf` for either name when this install's
//base is one of them (an unrelated mod called worldofsurf stays itself), else dir.
const char *FS_GamedirWireName(const char *dir)
{
	return (FS_GamedirIsIdentity(dir) && FS_Manifest_IdentityBase(fs_manifest))?fs_gamedir_aliases[0]:dir;
}

//returns the commandline arguments required to duplicate the fs details
char *FS_GetManifestArgs(void)
{
	char *homearg = com_homepathenabled?"-usehome ":"-nohome ";
	if (fs_manifest->filename)
		return va("%s-manifest %s -basedir %s", homearg, fs_manifest->filename, com_gamepath);
	
	return va("%s-game %s -basedir %s", homearg, pubgamedirfile, com_gamepath);
}
#ifdef SUBSERVERS
int FS_GetManifestArgv(const char **argv, int maxargs)
{
	int c = 0;
	if (maxargs < 5)
		return c;
	argv[c++] = com_homepathenabled?"-usehome ":"-nohome ";
	if (fs_manifest->filename)
	{
		argv[c++] = "-manifest";
		argv[c++] = fs_manifest->filename;
	}
	else
	{
		argv[c++] = "-game";
		argv[c++] = pubgamedirfile;
	}

	argv[c++] = "-basedir";
	argv[c++] = com_gamepath;

	argv[c++] = "+deathmatch";
	argv[c++] = *deathmatch.string?deathmatch.string:"0";

	argv[c++] = "+coop";
	argv[c++] = *coop.string?coop.string:"0";
	return c;
}
#endif

/*
//given a 'c:/foo/bar/' path, will extract 'bar'.
static void FS_ExtractDir(char *in, char *out, int outlen)
{
	char *end;
	if (!outlen)
		return;
	end = in + strlen(in);
	//skip over any trailing slashes
	while (end > in)
	{
		if (end[-1] == '/' || end[-1] == '\\')
			end--;
		else
			break;
	}

	//skip over the path
	while (end > in)
	{
		if (end[-1] != '/' && end[-1] != '\\')
			end--;
		else
			break;
	}

	//copy string into the dest
	while (--outlen)
	{
		if (*end == '/' || *end == '\\' || !*end)
			break;
		*out++ = *end++;
	}
	*out = 0;
}*/

qboolean FS_PathURLCache(const char *url, char *path, size_t pathsize)
{
	char tmp[MAX_QPATH];
	char *o = tmp;
	char *const e = tmp + sizeof(tmp) - 1;
	const char *i = url;
	strcpy(o, "downloads/");
	o += strlen(o);
	while(*i)
	{
		if (o >= e)
			return false;
		if (*i == ':' || *i == '?' || *i == '*' || *i == '&')
		{
			if (i[0] == ':' && i[1] == '/' && i[2] == '/')
			{
				i+=2;
				continue;
			}
			*o++ = '_';
			i++;
			continue;
		}
		if (*i == '\\')
		{
			*o++ = '/';
			i++;
			continue;
		}
		*o++ = *i++;
	}
	*o = 0;

	if (!FS_GetCleanPath(tmp, false, path, pathsize))
		return false;

	return true;
}

static ftemanifest_t *FS_Manifest_ChangeGameDir(const char *newgamedir)
{
	ftemanifest_t *man;

	if (*newgamedir && !FS_GamedirIsOkay(newgamedir, true))
		return fs_manifest;

	man = FS_Manifest_ReadMod(newgamedir);

	if (!man)
	{
		//generate a new manifest based upon the current one.
		man = FS_ReadDefaultManifest(com_gamepath, sizeof(com_gamepath), true);
		if (man && strcmp(man->installation, fs_manifest->installation))
		{
			FS_Manifest_Free(man);
			man = NULL;
		}
		if (!man)
			man = FS_Manifest_Clone(fs_manifest);
		FS_Manifest_PurgeGamedirs(man);
		if (*newgamedir)
		{
			char token[MAX_QPATH], quot[MAX_QPATH];
			char *dup = Z_StrDup(newgamedir);	//FIXME: is this really needed?
			newgamedir = dup;
			while ((newgamedir = COM_ParseStringSet(newgamedir, token, sizeof(token))))
			{
				if (!strcmp(newgamedir, ";"))
					continue;
				if (!*token)
					continue;

				Cmd_TokenizeString(va("gamedir %s", COM_QuotedString(token, quot, sizeof(quot), false)), false, false);
				FS_Manifest_ParseTokens(man);
			}
			Z_Free(dup);
		}
	}
	return man;
}

/*
================
COM_Gamedir

Sets the gamedir and path to a different directory.
================
*/
//FTESurf Patch 1022: the fields a search-path rebuild is built from.  Equal, a rebuild remounts
//the same paths: every Steam addon's VPKs unmounted and read again (~6 s, 245k files on Lex's PC).
static qboolean FS_StrSame(const char *a, const char *b)
{
	return !strcmp(a?a:"", b?b:"");
}
static qboolean FS_Manifest_SamePaths(ftemanifest_t *a, ftemanifest_t *b)
{
	size_t i;
	if (!a || !b)
		return false;
	if (a->homedirtype != b->homedirtype || !FS_StrSame(a->basedir, b->basedir) ||
		!FS_StrSame(a->installation, b->installation) || !FS_StrSame(a->mainconfig, b->mainconfig) ||
		!FS_StrSame(a->defaultexec, b->defaultexec) || !FS_StrSame(a->defaultoverrides, b->defaultoverrides))
		return false;
	for (i = 0; i < countof(a->gamepath); i++)
		if (a->gamepath[i].flags != b->gamepath[i].flags || !FS_StrSame(a->gamepath[i].path, b->gamepath[i].path))
			return false;
	for (i = 0; i < countof(a->package); i++)
		if (a->package[i].type != b->package[i].type || !FS_StrSame(a->package[i].path, b->package[i].path) ||
			!FS_StrSame(a->package[i].prefix, b->package[i].prefix) || !FS_StrSame(a->package[i].condition, b->package[i].condition) ||
			a->package[i].crcknown != b->package[i].crcknown || a->package[i].crc != b->package[i].crc)
			return false;
	return true;
}

void COM_Gamedir (const char *dir, const struct gamepacks *packagespaths)
{
	ftemanifest_t *man;
	COM_FlushTempoaryPacks();

	if (!fs_manifest)
		FS_ChangeGame(NULL, true, false);

	//we do allow empty here, for base.
	if (*dir && !FS_GamedirIsOkay(dir, true))
	{
		Con_Printf ("Gamedir should be a single filename, not \"%s\"\n", dir);
		return;
	}

	man = FS_Manifest_ChangeGameDir(dir);
	while(packagespaths && (packagespaths->package || packagespaths->path))
	{
		char quot[MAX_QPATH];
		char quot2[MAX_OSPATH];
		char quot3[MAX_OSPATH];
		char quot4[MAX_OSPATH];
		Cmd_TokenizeString(va("package %s %s%s %s%s %s%s",
					COM_QuotedString(packagespaths->path, quot, sizeof(quot), false),	//name
					packagespaths->subpath?"prefix ":"", packagespaths->subpath?COM_QuotedString(packagespaths->subpath, quot2, sizeof(quot2), false):"",	//prefix
					packagespaths->url    ?"mirror ":"", packagespaths->url    ?COM_QuotedString(packagespaths->url, quot3, sizeof(quot3), false):"",	//mirror
					packagespaths->package?"name "  :"", packagespaths->package?COM_QuotedString(packagespaths->package, quot4, sizeof(quot4), false):""	//
				), false, false);
		FS_Manifest_ParseTokens(man);
		packagespaths++;
	}
	//FTESurf Patch 1022: every serverdata asks for the gamedir it already has (cl_parse.c).  Not
	//in pure mode (the temporary-pack flush above dropped com_purepaths, which only the rebuild
	//restores), not with packages or a pending fs_changemod command (FS_ChangeGame runs that).
	//The rebuild's shader rescan is still wanted: a new map's pak or automount can redefine a
	//material the last map left live under the same name (R_LoadShader hands that one back).
	if (man != fs_manifest && !packagespaths && !fs_puremode && !fs_loadedcommand &&
		FS_Manifest_SamePaths(man, fs_manifest))
	{
		Con_DPrintf("gamedir \"%s\" unchanged, search paths kept\n", dir);
		FS_Manifest_Free(man);
#ifdef HAVE_CLIENT
		shader_needreload_why = "map change (search paths kept)";
		Shader_NeedReload(true);
#endif
	}
	else
		FS_ChangeGame(man, cfg_reload_on_gamedir.ival, false);

#ifdef HAVE_SERVER
	if (!*dir)
		dir = FS_GetGamedir(true);
	InfoBuf_SetStarKey (&svs.info, "*gamedir", FS_GamedirWireName(dir));	//FTESurf P1593: older clients mount what this names
#endif
}

static void QDECL Q_strnlowercatz(char *d, const char *s, int n)
{
	int c = strlen(d);
	d += c;
	n -= c;
	n -= 1;	//for the null
	while (*s && n-- > 0)
	{
		if (*s >= 'A' && *s <= 'Z')
			*d = (*s-'A') + 'a';
		else
			*d = *s;
		d++;
		s++;
	}
	*d = 0;
}

//pname must be of the form "gamedir/foo.pk3"
//as a special exception, we allow "downloads/*.pk3 too"
qboolean FS_GenCachedPakName(const char *pname, const char *crc, char *local, int llen)
{
	const char *fn;
	char hex[16];
	if (strstr(pname, "dlcache"))
	{
		*local = 0;
		return false;
	}

	if (!strncmp(pname, "downloads/", 10))
	{
		*local = 0;
		Q_strnlowercatz(local, pname, llen);
		return true;
	}

	for (fn = pname; *fn; fn++)
	{
		if (*fn == '\\' || *fn == '/')
		{
			fn++;
			break;
		}
	}
//	fn = COM_SkipPath(pname);
	if (fn == pname || !*fn)
	{	//only allow it if it has some game path first.
		*local = 0;
		return false;
	}
	{	//FTESurf P1593, identity installs only: the folder is the server's word. A long one or `~` (8.3
		//names: WORLDO~1) is refused; either identity in any spelling is this install's base, for the
		//download and the mount.
		char dir[64];	//MAX_QPATH is 128 here
		const char *own = NULL;
		if (FS_GamedirIdentityInstall())
		{
			if ((size_t)(fn - pname) > sizeof(dir) || memchr(pname, '~', fn - pname))
			{
				*local = 0;
				return false;
			}
			Q_strncpyz(dir, pname, fn - pname);
			own = FS_GamedirAlias(dir);
		}
		if (own)
			Q_snprintfz(local, llen, "%s/", own);
		else
			Q_strncpyz(local, pname, min((fn - pname) + 1, llen));
	}
	Q_strncatz(local, "dlcache/", llen);
	Q_strnlowercatz(local, fn, llen);
	if (crc && *crc)
	{
		Q_strncatz(local, ".", llen);
		snprintf(hex, sizeof(hex), "%0x", (unsigned int)strtoul(crc, NULL, 0));
		Q_strncatz(local, hex, llen);
	}
	return true;
}

#ifdef HAVE_CLIENT
#if 0
qboolean FS_LoadPackageFromFile(vfsfile_t *vfs, char *pname, char *localname, int *crc, unsigned int flags)
{
	int i;
	char *ext = "zip";//(pname);
	searchpathfuncs_t *handle;
	searchpath_t *oldlist = NULL;

	searchpath_t *sp;

	com_fschanged = true;

	for (i = 0; i < sizeof(searchpathformats)/sizeof(searchpathformats[0]); i++)
	{
		if (!searchpathformats[i].extension || !searchpathformats[i].OpenNew)
			continue;
		if (!Q_strcasecmp(ext, searchpathformats[i].extension))
		{
			handle = searchpathformats[i].OpenNew (vfs, localname);
			if (!handle)
			{
				Con_Printf("file %s isn't a %s after all\n", pname, searchpathformats[i].extension);
				break;
			}
			if (crc)
			{
				int truecrc = handle->GeneratePureCRC(handle, 0, false);
				if (truecrc != *crc)
				{
					*crc = truecrc;
					handle->ClosePath(handle);
					return false;
				}
			}
			sp = FS_AddPathHandle(&oldlist, pname, localname, handle, flags, (unsigned int)-1);

			if (sp)
			{
				com_fschanged = true;
				return true;
			}
		}
	}

	VFS_CLOSE(vfs);
	return false;
}
#endif

//'small' wrapper to open foo.zip/bar to read files within zips that are not part of the gamedir.
//name needs to be null terminated. recursive. pass null for search.
//name is restored to its original state after the call, only technically not const
vfsfile_t *CL_OpenFileInPackage(searchpathfuncs_t *search, char *name)
{
	int found;
	vfsfile_t *f;
	flocation_t loc;
	char e, *n;
	char ext[8];
	char *end;
	int i;

	//keep chopping off the last part of the filename until we get an actual package
	//once we do, recurse into that package

	end = name + strlen(name);

	while (end > name)
	{
		e = *end;
		*end = 0;

		if (!e)
		{
			//always open the last file properly.
			loc.search = NULL;
			if (search)
				found = search->FindFile(search, &loc, name, NULL);
			else
				found = FS_FLocateFile(name, FSLF_IFFOUND, &loc); 
			if (found)
			{
				f = (search?search:loc.search->handle)->OpenVFS(search?search:loc.search->handle, &loc, "rb");
				if (f)
					return f;
			}
		}
		else
		{
			COM_FileExtension(name, ext, sizeof(ext));
			for (i = 0; i < sizeof(searchpathformats)/sizeof(searchpathformats[0]); i++)
			{
				if (!searchpathformats[i].extension || !searchpathformats[i].OpenNew)
					continue;
				if (!Q_strcasecmp(ext, searchpathformats[i].extension))
				{
					loc.search = NULL;
					if (search)
						found = search->FindFile(search, &loc, name, NULL);
					else
						found = FS_FLocateFile(name, FSLF_IFFOUND, &loc); 
					if (found)
					{
						f = (search?search:loc.search->handle)->OpenVFS(search?search:loc.search->handle, &loc, "rb");
						if (f)
						{
							searchpathfuncs_t *newsearch = searchpathformats[i].OpenNew(f, search?search:loc.search->handle, name, name, "");
							if (newsearch)
							{
								f = CL_OpenFileInPackage(newsearch, end+1);
								newsearch->ClosePath(newsearch);
								if (f)
								{
									*end = e;
									return f;
								}
							}
							else
								VFS_CLOSE(f);
						}
						break;
					}
				}
			}
		}

		n = COM_SkipPath(name);
		*end = e;
		end = n-1;
	}
	return NULL;
}

//some annoying struct+func to prefix the enumerated file name properly.
struct CL_ListFilesInPackageCB_s
{
	char *nameprefix;
	size_t nameprefixlen;

	int (QDECL *func)(const char *fname, qofs_t fsize, time_t mtime, void *parm, searchpathfuncs_t *spath);
	void *parm;
	searchpathfuncs_t *spath;
};
static int QDECL CL_ListFilesInPackageCB(const char *fname, qofs_t fsize, time_t mtime, void *parm, searchpathfuncs_t *spath)
{
	struct CL_ListFilesInPackageCB_s *cb = parm;
	char name[MAX_OSPATH];
	if (cb->nameprefixlen)
	{
		memcpy(name, cb->nameprefix, cb->nameprefixlen-1);
		name[cb->nameprefixlen-1] = '/';
		Q_strncpyz(name+cb->nameprefixlen, fname, sizeof(name)-(cb->nameprefixlen));
		return cb->func(name, fsize, mtime, cb->parm, cb->spath);
	}
	else
		return cb->func(fname, fsize, mtime, cb->parm, cb->spath);
}

//'small' wrapper to list foo.zip/* to list files within zips that are not part of the gamedir.
//same rules as CL_OpenFileInPackage, except that wildcards should only be in the final part
qboolean CL_ListFilesInPackage(searchpathfuncs_t *search, char *name, int (QDECL *func)(const char *fname, qofs_t fsize, time_t mtime, void *parm, searchpathfuncs_t *spath), void *parm, void *recursioninfo)
{
	int found;
	vfsfile_t *f;
	flocation_t loc;
	char e, *n;
	char ext[8];
	char *end;
	int i;
	qboolean ret = false;
	struct CL_ListFilesInPackageCB_s cb;
	cb.nameprefix = recursioninfo?recursioninfo:name;
	cb.nameprefixlen = name-cb.nameprefix;
	cb.func = func;
	cb.parm = parm;

	//keep chopping off the last part of the filename until we get an actual package
	//once we do, recurse into that package

	end = name + strlen(name);

	while (end > name)
	{
		e = *end;
		*end = 0;

		COM_FileExtension(name, ext, sizeof(ext));
		for (i = 0; i < countof(searchpathformats); i++)
		{
			if (!searchpathformats[i].extension || !searchpathformats[i].OpenNew)
				continue;
			if (!Q_strcasecmp(ext, searchpathformats[i].extension))
			{
				loc.search = NULL;
				if (search)
					found = search->FindFile(search, &loc, name, NULL);
				else
					found = FS_FLocateFile(name, FSLF_IFFOUND, &loc); 
				if (found)
				{
					f = (search?search:loc.search->handle)->OpenVFS(search?search:loc.search->handle, &loc, "rb");
					if (f)
					{
						searchpathfuncs_t *newsearch = searchpathformats[i].OpenNew(f, search?search:loc.search->handle, name, name, "");
						if (newsearch)
						{
							ret = CL_ListFilesInPackage(newsearch, end+1, func, parm, cb.nameprefix);
							newsearch->ClosePath(newsearch);
							if (ret)
							{
								*end = e;
								return ret;
							}
						}
						else
							VFS_CLOSE(f);
					}
				}
				break;
			}
		}

		n = COM_SkipPath(name);
		*end = e;
		end = n-1;
	}

	//always open the last file properly.
	loc.search = NULL;
	if (search)
		ret = search->EnumerateFiles(search, name, CL_ListFilesInPackageCB, &cb);
	else
	{
		ret = true;
		if (ret)
			COM_EnumerateFiles(name, CL_ListFilesInPackageCB, &cb);
	}
	return ret;
}

//FTESurf Patch 1022: a name in a server-pack list the filesystem could mount (a registered
//archive extension).  A Source server lists only its map's .bsp, which nothing mounts.
static qboolean FS_PureListMountable(const char *names)
{
	char nametok[MAX_QPATH], ext[16];
	size_t i;
	while (names)
	{
		names = COM_ParseOut(names, nametok, sizeof(nametok));
		if (!*nametok)
			continue;
		COM_FileExtension(nametok, ext, sizeof(ext));
		for (i = 0; i < countof(searchpathformats); i++)
			if (searchpathformats[i].extension && searchpathformats[i].OpenNew &&
				!Q_strcasecmp(ext, searchpathformats[i].extension))
				return true;
	}
	return false;
}

void FS_PureMode(const char *gamedir, int puremode, char *purenamelist, char *purecrclist, char *refnamelist, char *refcrclist, int pureseed)
{
	ftemanifest_t *man;
	qboolean pureflush;

#ifdef HAVE_SERVER
	//if we're the server, we can't be impure.
	if (sv.state)
		return;
#endif

	if (puremode == fs_puremode && fs_pureseed == pureseed)
	{
		if ((!purenamelist && !fs_purenames) || !strcmp(fs_purenames?fs_purenames:"", purenamelist?purenamelist:""))
			if ((!purecrclist && !fs_purecrcs) || !strcmp(fs_purecrcs?fs_purecrcs:"", purecrclist?purecrclist:""))
				if ((!refnamelist && !fs_refnames) || !strcmp(fs_refnames?fs_refnames:"", refnamelist?refnamelist:""))
					if ((!refcrclist && !fs_refcrcs) || !strcmp(fs_refcrcs?fs_refcrcs:"", refcrclist?refcrclist:""))
						return;
	}

	//FTESurf Patch 1022: outside pure mode the lists only add packages from the download cache, so
	//lists that name nothing mountable change no search path; a rebuild per map change cost ~6 s.
	if (!gamedir && !puremode && !fs_puremode && !refnamelist && !refcrclist && !fs_refnames && !fs_refcrcs &&
		!FS_PureListMountable(fs_purenames) && !FS_PureListMountable(purenamelist))
	{
		Z_Free(fs_purenames);
		Z_Free(fs_purecrcs);
		fs_purenames = purenamelist?Z_StrDup(purenamelist):NULL;
		fs_purecrcs = purecrclist?Z_StrDup(purecrclist):NULL;
		fs_pureseed = pureseed;
		Con_DPrintf("server packs %s: nothing to mount, search paths kept\n", purenamelist?purenamelist:"(none)");
		return;
	}

	Z_Free(fs_purenames);
	Z_Free(fs_purecrcs);
	Z_Free(fs_refnames);
	Z_Free(fs_refcrcs);

	pureflush = (fs_puremode != 2 && puremode == 2);
	fs_puremode = puremode;
	fs_purenames = purenamelist?Z_StrDup(purenamelist):NULL;
	fs_purecrcs = purecrclist?Z_StrDup(purecrclist):NULL;
	fs_pureseed = pureseed;
	fs_refnames = refnamelist?Z_StrDup(refnamelist):NULL;
	fs_refcrcs = refcrclist?Z_StrDup(refcrclist):NULL;

	if (gamedir)
		man	= FS_Manifest_ChangeGameDir(gamedir);
	else
		man = fs_manifest;

	FS_ChangeGame(man, false, false);

	if (pureflush)
	{
#ifdef HAVE_CLIENT
		Shader_NeedReload(true);
#endif
		Mod_ClearAll();
		Cache_Flush();
	}
}

int FS_PureOkay(void)
{
	qboolean ret = true;
	//returns true if all pure packages that we're meant to need could load.
	//if they couldn't then they won't override things, or the game will just be completely screwed due to having absolutely no game data
	if (fs_puremode == 1 && fs_purenames && *fs_purenames && fs_purecrcs && *fs_purecrcs)
	{
		char crctok[64];
		char nametok[MAX_QPATH];
		char nametok2[MAX_QPATH];
		searchpath_t *sp = com_purepaths;
		char *names = fs_purenames, *pname;
		char *crcs = fs_purecrcs;
		int crc;
		qboolean required;

		while(names && crcs)
		{
			crcs = COM_ParseOut(crcs, crctok, sizeof(crctok));
			names = COM_ParseOut(names, nametok, sizeof(nametok));

			crc = strtoul(crctok, NULL, 0);
			if (!crc)
				continue;

			pname = nametok;

			if (fs_refnames && fs_refcrcs)
			{	//q3 is annoying as hell
				int crc2;
				char *rc = fs_refcrcs;
				char *rn = fs_refnames;
				pname = "";
				for (; rc && rn; )
				{
					rc = COM_ParseOut(rc, crctok, sizeof(crctok));
					rn = COM_ParseOut(rn, nametok2, sizeof(nametok2));
					crc2 = strtoul(crctok, NULL, 0);
					if (crc2 == crc)
					{
						COM_DefaultExtension(nametok2, ".pk3", sizeof(nametok2));
						pname = nametok2;
						break;
					}
				}
			}
			required = *pname == '*';
			if (*pname == '*')	// * means that its 'referenced' (read: actually useful) thus should be downloaded, which is not relevent here.
			{
				required = true;
				pname++;
			}
			else
				required = false;

			if (sp && sp->crc_check == crc)
			{
				sp = sp->nextpure;
				continue;
			}
			else if (!required)	//if its not referenced, then its not needed, and we probably didn't bother to download it. this might be an issue with sv_pure 1, but that has its own issues.
				continue;
			else //if (!sp)
			{
//				if (!CL_CheckDLFile(va("package/%s", pname)))
//					if (CL_CheckOrEnqueDownloadFile(pname, va("%s.%i", pname, crc), DLLF_NONGAME))
//						return -1;
				Con_Printf(CON_ERROR"Pure package %s:%08x missing.\n", pname, crc);
				ret = false;
			}
		}
	}

	return ret;
}
#endif

#ifdef Q3CLIENT
char *FSQ3_GenerateClientPacksList(char *buffer, int maxlen, int basechecksum)
{	//this is for q3 compatibility.

	flocation_t loc;
	int numpaks = 0;
	searchpath_t *sp;

	if (FS_FLocateFile("vm/cgame.qvm", FSLF_IFFOUND, &loc))
	{
		Q_strncatz(buffer, va("%i ", loc.search->crc_reply), maxlen);
		basechecksum ^= loc.search->crc_reply;
	}
	else Q_strncatz(buffer, va("%i ", 0), maxlen);

	if (FS_FLocateFile("vm/ui.qvm", FSLF_IFFOUND, &loc))
	{
		Q_strncatz(buffer, va("%i ", loc.search->crc_reply), maxlen);
		basechecksum ^= loc.search->crc_reply;
	}
	else Q_strncatz(buffer, va("%i ", 0), maxlen);

	Q_strncatz(buffer, "@ ", maxlen);

	for (sp = com_purepaths; sp; sp = sp->nextpure)
	{
		if (sp->crc_reply)
		{
			Q_strncatz(buffer, va("%i ", sp->crc_reply), maxlen);
			basechecksum ^= sp->crc_reply;
			numpaks++;
		}
	}

	basechecksum ^= numpaks;
	Q_strncatz(buffer, va("%i ", basechecksum), maxlen);

	return buffer;
}
#endif

/*
================
FS_ReloadPackFiles
================

Called when the client has downloaded a new pak/pk3 file
*/
static void FS_ReloadPackFilesFlags(unsigned int reloadflags)
{
	searchpath_t	*oldpaths;
	searchpath_t	*next;
	int i, j;
	int orderkey;
	unsigned int fl;

	COM_AssertMainThread("FS_ReloadPackFilesFlags");
	COM_WorkerFullSync();

	orderkey = 0;
	if (com_purepaths)
		for (next = com_purepaths; next; next = next->nextpure)
			next->orderkey = ++orderkey;
	if (fs_puremode < 2)
		for (next = com_purepaths; next; next = next->nextpure)
			next->orderkey = ++orderkey;

	oldpaths = com_searchpaths;
	com_searchpaths = NULL;
	com_purepaths = NULL;
	com_base_searchpaths = NULL;
	gameonly_gamedir = gameonly_homedir = NULL;

#if defined(ENGINE_HAS_ZIP) && defined(PACKAGE_PK3)
	{
		searchpathfuncs_t *pak;
		vfsfile_t *vfs;
		vfs = VFSOS_Open(com_argv[0], "rb");
		pak = FSZIP_LoadArchive(vfs, NULL, com_argv[0], com_argv[0], "");
		if (pak)	//logically should have SPF_EXPLICIT set, but that would give it a worse gamedir depth
		{
			FS_AddPathHandle(&oldpaths, "", com_argv[0], pak, "", SPF_COPYPROTECTED, reloadflags);
		}
	}
#endif

/*#ifdef FTE_SDL3
	{	//FIXME: this is generally just $binarydir/
		searchpathfuncs_t *pak = Sys_OpenTitleStore();
		if (pak)
			FS_AddPathHandle(&oldpaths, "", "$sdldata", pak, "", SPF_PRIVATE|SPF_COPYPROTECTED|SPF_VIRTUAL, reloadflags);
	}
#endif*/

#if defined(HAVE_LEGACY) && defined(PACKAGE_PK3)
	{
		searchpathfuncs_t *pak;
		vfsfile_t *vfs;
		char pakname[MAX_OSPATH];
		int i;
		static char *names[] = {"QuakeEX.kpf", "Q2Game.kpf"};	//need a better way to handle this rubbish. fucking mod-specific translations being stored in the engine-specific data.
		for (i = 0; i < countof(names); i++)
		{
			Q_snprintfz(pakname, sizeof(pakname), "%s%s", com_gamepath, names[i]);
			vfs = VFSOS_Open(pakname, "rb");
			pak = FSZIP_LoadArchive(vfs, NULL, pakname, pakname, "");
			if (pak)	//logically should have SPF_EXPLICIT set, but that would give it a worse gamedir depth
			{
				FS_AddPathHandle(&oldpaths, "", pakname, pak, "", SPF_COPYPROTECTED, reloadflags);
				break;
			}
		}
	}
#endif

	i = COM_CheckParm ("-basepack");
	while (i && i < com_argc-1)
	{
		const char *pakname = com_argv[i+1];
		searchpathfuncs_t *pak;
		const char *prefix = (i+2 >= com_argc)?NULL:com_argv[i+2];
		vfsfile_t *vfs = VFSOS_Open(pakname, "rb");
		if (!prefix || *prefix == '-' || *prefix == '+')
			prefix = NULL;	//some other came here.
		pak = FS_OpenPackByExtension(vfs, NULL, pakname, pakname, prefix);
		if (pak)	//logically should have SPF_EXPLICIT set, but that would give it a worse gamedir depth
			FS_AddPathHandle(&oldpaths, "", pakname, pak, prefix, SPF_COPYPROTECTED, reloadflags);
		i = COM_CheckNextParm ("-basepack", i);
	}

#ifdef NQPROT
	standard_quake = true;
#endif
	for (i = 0; i < countof(fs_manifest->gamepath); i++)
	{
		char *dir = fs_manifest->gamepath[i].path;
		if (dir && (fs_manifest->gamepath[i].flags&GAMEDIR_BASEGAME))
		{
			//paths should be validated before here, when parsing the manifest.
			
#ifdef NQPROT
			//vanilla NQ uses a slightly different protocol when started with -rogue or -hipnotic (and by extension -quoth).
			//QW+FTE protocols don't care so we can get away with being a little loose here
			if (!strcmp(dir, "rogue") || !strcmp(dir, "hipnotic") || !strcmp(dir, "quoth"))
				standard_quake = false;
#endif

			fl = SPF_EXPLICIT;
			if (!(fs_manifest->gamepath[i].flags&GAMEDIR_READONLY))
				fl |= SPF_WRITABLE;
			if (fs_manifest->gamepath[i].flags&GAMEDIR_PRIVATE)
				fl |= SPF_PRIVATE;
			if (fs_manifest->gamepath[i].flags&GAMEDIR_QSHACK)
				fl |= SPF_QSHACK;

			if (fs_manifest->gamepath[i].flags&GAMEDIR_USEBASEDIR)
			{	//for doom - loading packages without an actual gamedir. note that this does not imply that we can write anything.
				searchpathfuncs_t *handle = VFSOS_OpenPath(NULL, NULL, com_gamepath, com_gamepath, "");
				searchpath_t *search = (searchpath_t*)Z_Malloc (sizeof(searchpath_t));
				search->flags = 0;
				search->handle = handle;
				Q_strncpyz(search->purepath, "", sizeof(search->purepath));
				Q_strncpyz(search->logicalpath, com_gamepath, sizeof(search->logicalpath));

				FS_AddDataFiles(&oldpaths, search->purepath, search->logicalpath, search, fl, reloadflags);

				handle->ClosePath(handle);
				Z_Free(search);
			}
			else if (fs_manifest->gamepath[i].flags&GAMEDIR_STEAMGAME)
			{
				char steamdir[MAX_OSPATH];
				char *sl;
				dir += 6;
				sl = strchr(dir, '/');
				if (*sl)
				{
					if (Sys_SteamHasFile(steamdir, sizeof(steamdir), dir, ""))
						FS_AddSingleGameDirectory(&oldpaths, /*pure*/dir, steamdir, reloadflags, SPF_COPYPROTECTED|(fl&~SPF_WRITABLE));
				}
			}
			else
			{
				if (!FS_GamedirIsOkay(dir, true))
					continue;
				FS_AddGameDirectory(&oldpaths, dir, reloadflags, fl);
			}
		}
	}

	//now mark the depth values
	if (com_searchpaths)
		for (next = com_searchpaths->next; next; next = next->next)
			next->flags |= SPF_BASEPATH;
	com_base_searchpaths = com_searchpaths;

	for (i = 0; i < countof(fs_manifest->gamepath); i++)
	{
		char *dir = fs_manifest->gamepath[i].path;
		if (dir && !(fs_manifest->gamepath[i].flags&GAMEDIR_BASEGAME))
		{
			for (j = 0; j < countof(fs_manifest->gamepath); j++)
			{
				char *dir2 = fs_manifest->gamepath[j].path;
				if (dir2 && (fs_manifest->gamepath[i].flags&GAMEDIR_BASEGAME) && !strcmp(dir, dir2))
					break;
			}
			if (j < countof(fs_manifest->gamepath))
				continue;	//already loaded above. don't mess up gameonly_gamedir.

			fl = SPF_EXPLICIT;
			if (!(fs_manifest->gamepath[i].flags&GAMEDIR_READONLY))
				fl |= SPF_WRITABLE;
			if (fs_manifest->gamepath[i].flags&GAMEDIR_PRIVATE)
				fl |= SPF_PRIVATE;
			if (fs_manifest->gamepath[i].flags&GAMEDIR_QSHACK)
				fl |= SPF_QSHACK;

			if (*dir == '*')
			{	//just in case... shouldn't be needed.
				dir++;
				fl |= GAMEDIR_PRIVATE;
			}

			if (fs_manifest->gamepath[i].flags & GAMEDIR_SPECIAL)
				; //don't.
			else
			{
				//don't use evil gamedir names.
				if (!FS_GamedirIsOkay(dir, true))
					continue;
				FS_AddGameDirectory(&oldpaths, dir, reloadflags, fl);
			}
		}
	}

	/*
	  FTESurf Patch 330 -- the cache and the downloads came inside the gamedir.

	  P38 and P186 put them at <gamedir>_downloads and <gamedir>_cache, SIBLINGS of
	  the gamedir, so the gamedir would "stay pure".  Eighty builds later the
	  install root carried two directories that belong to the mod but are not in
	  it, and the mod's own folder structure was the thing that looked broken:
	  ftesurf/ beside ftesurf_cache/ beside ftesurf_downloads/, the last holding
	  exactly one subdirectory (csprogsvers/).  Purity was never the point --
	  deletability was -- and <gamedir>/cache and <gamedir>/downloads delete just
	  as wholesale as the siblings did, with nothing of the mod's outside it.

	  WHAT MOVED: the two FS_NativePath cases above (the single place either path
	  is ever composed), the read mount below, and the directories on disk.  The
	  addon sibling convention is UNTOUCHED and must stay so: a Steam game's own
	  cstrike_downloads is Valve's layout, not ours, and the probes at
	  FS_Addon_Mount / FS_IndexArchive still use "%s_downloads" on the ADDON's
	  syspath.  Only the gamedir's own two directories folded in.

	  MOUNT STILL NEEDED, and now more than before: a searchpath root is a
	  directory whose CONTENTS address the filesystem root, so ftesurf/downloads
	  is not reachable as "csprogsvers/<crc>.dat" by merely being inside the
	  gamedir -- the mount is what makes that true, exactly as the sibling mount
	  did.  SPF_ADDON keeps it below the mod, so a stale download can still never
	  shadow a mod asset.
	*/
	//nettest P38: mount <gamedir>/downloads as a LOW-priority (read) searchpath so loose files the client
	//downloads there (DL_Begun -> FS_GAMEDOWNLOADS) are found by FS_FLocateFile and load with the game.
	//Rebuilt every reload like the gamedirs (persists across maps).
	//Low-level add (FS_GetOldPath/VFSOS_OpenPath + FS_AddPathHandle) so we do NOT clobber gamedirfile/
	//pubgamedirfile/gameonly_gamedir the way FS_AddSingleGameDirectory/FS_AddGameDirectory would. Base
	//follows com_homepathenabled to match the FS_GAMEDOWNLOADS write path. SPF_ADDON => appended at the
	//TAIL (BELOW the mod, mirroring the cstrike_downloads precedent in FS_Addon_Mount) so the mod's own
	//files always win and a stale download can never shadow a mod asset; an addon path is also never a
	//write target. NOT SPF_COPYPROTECTED (our own files; keep them re-servable) / NOT SPF_TEMPORARY (would
	//be purged at map change). VFSOS_OpenPath tolerates a not-yet-existing dir, so the first download is
	//found without a remount. Downloads still WRITE via the FS_GAMEDOWNLOADS system path, not this path.
	if (*gamedirfile)
	{
		char dldir[MAX_OSPATH];
		char dlpath[MAX_OSPATH];
		const char *dlbase = com_homepathenabled ? com_homepath : com_gamepath;
		unsigned int keptflags = 0;
		searchpathfuncs_t *dlhandle;
		Q_snprintfz(dldir, sizeof(dldir), "%s/downloads", gamedirfile);	//ftesurf P330: was the <gamedir>_downloads sibling
		if (FS_FixupFileCase(dlpath, sizeof(dlpath), dlbase, dldir, true))
		{
			dlhandle = FS_GetOldPath(&oldpaths, dlpath, &keptflags);
			if (!dlhandle)
				dlhandle = VFSOS_OpenPath(NULL, NULL, dlpath, dlpath, "");
			if (dlhandle)
				FS_AddPathHandleOrigin(&oldpaths, dldir, dlpath, dlhandle, "", SPF_ADDON|keptflags|SPF_ISDIR, reloadflags, FSORIGIN_DIRECTORY, 0, 0, dlpath, "");
		}
	}

	/* ftesurf (P186/P197): <gamedir>/cache is deliberately NOT mounted here any more.

	P186 mounted it at this point, one line below _downloads, on the reasoning that
	SPF_ADDON appends at the tail so it must be below everything real.  That reasoning was
	wrong, and it is the one ordering rule this codebase has been careful about since Patch
	8: FS_RemountAddons runs at the END of this function (:6040), AFTER this point, so a
	cache mounted here outranked cstrike, hl2 and momentum -- the fs_addons.txt games that
	hold nearly all of this mod's content.

	P197 mounts the cache per pack instead, from FS_AutoMountForMap, in the exact slot the
	pack it replaces would have taken (see FS_Cache_MountFor).  Ordering is then unchanged
	by construction rather than by a second rule that has to be kept in step with this one,
	and a map that needs no pack mounts no cache at all.

	Nothing else needed this mount: the harvest writes through FS_WriteFile(FS_GAMECACHE)
	and the manifests are read through FS_MallocFile(FS_GAMECACHE), both of which are native
	paths (FS_NativePath's FS_GAMECACHE case) and never consult com_searchpaths.  The mount
	existed only so cached files could be read back, which is exactly what the per-pack
	mount does properly. */

	FS_AddDownloadManifestPackages(&oldpaths, reloadflags);

	/*sv_pure: Reload pure paths*/
	if (fs_purenames && fs_purecrcs)
	{
		char crctok[64];
		char nametok[MAX_QPATH];
		char nametok2[MAX_QPATH];
		searchpath_t *sp, *lastpure = NULL;
		char *names = fs_purenames, *pname;
		char *crcs = fs_purecrcs;
		int crc;

		for (sp = com_searchpaths; sp; sp = sp->next)
		{
			if (sp->handle->GeneratePureCRC)
			{
				sp->nextpure = (void*)0x1;
				if (sp->crc_seed != fs_pureseed)
				{
					sp->crc_seed = fs_pureseed;
					sp->crc_reply = sp->handle->GeneratePureCRC(sp->handle, &sp->crc_seed);
				}
			}
			else
			{
				sp->nextpure = NULL;
				sp->crc_check = 0;
				sp->crc_reply = 0;
			}
		}

		while(names && crcs)
		{
			crcs = COM_ParseOut(crcs, crctok, sizeof(crctok));
			names = COM_ParseOut(names, nametok, sizeof(nametok));

			crc = strtoul(crctok, NULL, 0);
			if (!*crctok)
				continue;
			if (!strcmp(crctok, "-"))
				*crctok = 0;

			pname = nametok;

			if (fs_refnames && fs_refcrcs)
			{	//q3 is annoying as hell
				int crc2;
				char *rc = fs_refcrcs;
				char *rn = fs_refnames;
				pname = "";
				for (; rc && rn; )
				{
					rc = COM_ParseOut(rc, crctok, sizeof(crctok));
					rn = COM_ParseOut(rn, nametok2, sizeof(nametok2));
					crc2 = strtoul(crctok, NULL, 0);
					if (crc2 == crc)
					{
						COM_DefaultExtension(nametok2, ".pk3", sizeof(nametok2));
						pname = nametok2;
						break;
					}
				}
			}
			if (*pname == '*')	// * means that its 'referenced' (read: actually useful) thus should be downloaded, which is not relevent here.
				pname++;

			for (sp = com_searchpaths; sp; sp = sp->next)
			{
				if (sp->nextpure == (void*)0x1)	//don't add twice.
					if ((*crctok && sp->crc_check == crc) ||
						(!*crctok && !strcmp(COM_SkipPath(sp->purepath), COM_SkipPath(pname))))
					{
						if (fs_puremode)
						{
							if (lastpure)
								lastpure->nextpure = sp;
							else
								com_purepaths = sp;
							sp->nextpure = NULL;
							lastpure = sp;
						}
						break;
					}
			}
			if (!fs_puremode && !sp)
			{	//if we're not pure, we don't care if the version differs. don't load the server's version.
				//this works around 1.01 vs 1.06 issues.
				for (sp = com_searchpaths; sp; sp = sp->next)
				{
					if (!Q_strcasecmp(pname, sp->purepath))
						break;
				}
			}
			//if its not already loaded (via wildcards), load it from the download cache, if we can
			if (!sp && *pname)
			{
				char local[MAX_OSPATH];
				char rlocal[MAX_OSPATH];
				vfsfile_t *vfs;
				char ext[8];
				void *handle;
				int i;
				COM_FileExtension(pname, ext, sizeof(ext));

				if (FS_GenCachedPakName(pname, crctok, rlocal, sizeof(rlocal)) && FS_SystemPath(rlocal, FS_ROOT, local, sizeof(local)))
				{
					unsigned int keptflags;

					handle = FS_GetOldPath(&oldpaths, local, &keptflags);
					if (handle)
					{
						sp = FS_AddPathHandle(&oldpaths, pname, local, handle, "", SPF_COPYPROTECTED|SPF_UNTRUSTED|SPF_SERVER|keptflags, (unsigned int)-1);
						if (!sp)
							continue;	//some kind of error...
						if ((*crctok && sp->crc_check == crc) || !*crctok)
						{
							if (fs_puremode)
							{
								if (lastpure)
									lastpure->nextpure = sp;
								else
									com_purepaths = sp;
								sp->nextpure = NULL;
								lastpure = sp;
							}
						}
						//else crc mismatched...
						continue;
					}
					vfs = FS_OpenVFS(rlocal, "rb", FS_ROOT);
				}
				else
					vfs = NULL;
				if (vfs)
				{
					for (i = 0; i < sizeof(searchpathformats)/sizeof(searchpathformats[0]); i++)
					{
						if (!searchpathformats[i].extension || !searchpathformats[i].OpenNew)
							continue;
						if (!Q_strcasecmp(ext, searchpathformats[i].extension))
						{
							handle = searchpathformats[i].OpenNew (vfs, NULL, local, local, "");
							if (!handle)
								break;
							sp = FS_AddPathHandle(&oldpaths, pname, local, handle, "", SPF_COPYPROTECTED|SPF_UNTRUSTED|SPF_SERVER, (unsigned int)-1);

							if ((*crctok && sp->crc_check == crc) || !*crctok)
							{
								if (fs_puremode)
								{
									if (lastpure)
										lastpure->nextpure = sp;
									else
										com_purepaths = sp;
									sp->nextpure = NULL;
									lastpure = sp;
								}
							}
							break;
						}
					}
				}

				if (!sp)
					Con_DPrintf(CON_ERROR"Pure package %s:%08x wasn't found\n", pname, crc);
			}
		}
	}

	while(oldpaths)
	{
		fs_restarts++;

		next = oldpaths->next;

		Con_DPrintf("%s is no longer needed\n", oldpaths->logicalpath);
		oldpaths->handle->ClosePath(oldpaths->handle);
		Z_Free(oldpaths);
		oldpaths = next;
	}
	FS_SessionMounts_Forget();	//never re-added by a rebuild; CSQC asks again when it needs them


	i = orderkey;
	orderkey = 0;
	next = NULL;
	if (com_purepaths)
		for (next = com_purepaths; next; next = next->nextpure)
			if (next->orderkey != ++orderkey)
				break;
	if (!next && fs_puremode < 2)
		for (next = com_purepaths; next; next = next->nextpure)
			if (next->orderkey != ++orderkey)
				break;

	//nettest: ALSO flush on any rebuild (reloadflags), not just pure-path changes.  The old pure-only
	//condition missed plain searchpath swaps: oldpaths were already ClosePath'd above, yet their file
	//buckets stayed in filesystemhash, so FS_RemountAddons below rebuilt the hash on top of stale/dangling
	//buckets -> garbage-pointer crash in Hash_GetInsensitiveBucket when a client connects (the COM_Gamedir
	//reload re-mounts the fs_addons games, ~60k files, into the un-flushed hash).
	if (next || i != orderkey || reloadflags)//some path changed. make sure the fs cache is flushed.
		FS_FlushFSHashReally(false);

#ifdef HAVE_CLIENT
	Shader_NeedReload(true);
#endif
//	Mod_ClearAll();
//	Cache_Flush();
	if (reloadflags)
		FS_RemountAddons(reloadflags);	//nettest (P8): (re)mount EVERY fs_load addon game at lowest priority after base+mod are up. A genuine rebuild (fs_restart/gamedir switch) is from-scratch with no live lazy-menu map to dangle, so remounting every persisted addon here is correct and keeps the user's games across a restart. On-demand lazy mounting is purely add-only (FS_UseAddons_f), never a rebuild.
}

void FS_UnloadPackFiles(void)
{
	if (Sys_LockMutex(fs_thread_mutex))
	{
		FS_ReloadPackFilesFlags(0);
		Sys_UnlockMutex(fs_thread_mutex);
	}
}

void FS_ReloadPackFiles(void)
{
	//extra junk is to ensure the palette is reloaded if that changed.
	flocation_t oldloc[countof(vidfilenames)];
	flocation_t newloc = {NULL};
	size_t i;

	if (!FS_GameIsInitialised())
	{
		ftemanifest_t *man = FS_ReadDefaultManifest(com_gamepath, 0, true);
		if (man)
		{
			FS_ChangeGame(man, true, false);
			return;
		}
	}

	for (i = 0; i < countof(vidfilenames); i++)
		FS_FLocateFile(vidfilenames[i], 0, &oldloc[i]);

	if (Sys_LockMutex(fs_thread_mutex))
	{
		FS_ReloadPackFilesFlags(~0);
		Sys_UnlockMutex(fs_thread_mutex);
	}

	for (i = 0; i < countof(vidfilenames); i++)
	{
		FS_FLocateFile(vidfilenames[i], 0, &newloc);
		if (oldloc[i].search != newloc.search)
		{	//okay, so this file changed... reload the video stuff
			Cbuf_AddText("vid_reload\n", RESTRICT_LOCAL);
			break;
		}
	}
}

static void FS_ReloadPackFiles_f(void)
{
	//FTESurf Patch 485: refuse an insecure caller.  Registered with no restriction
	//level, and it rebuilds the whole filesystem from an arbitrary flag word.  The
	//mod's own sv_player.qc calls it "the single most expensive command in the
	//build" and notes the dangling-bucket crash this file documents, so one stuffed
	//line is a denial of service before it is anything else.  Every internal caller
	//re-queues it at RESTRICT_LOCAL and is unaffected.
	if (Cmd_IsInsecure())
	{
		Con_Printf("Blocking insecure command: %s %s\n", Cmd_Argv(0), Cmd_Args());
		return;
	}
	FS_SteamLibs_Reset();	//P1636: a remounted drive or an edited list is looked at again

	if (Sys_LockMutex(fs_thread_mutex))
	{
		if (*Cmd_Argv(1))
			FS_ReloadPackFilesFlags(atoi(Cmd_Argv(1)));
		else
			FS_ReloadPackFilesFlags(~0);
		Sys_UnlockMutex(fs_thread_mutex);
	}
	if (host_initialized)
		FS_BeginManifestUpdates();
}

//=================================================================
//ftesurf (P182): find Steam games on a machine with more than one library folder
//=================================================================
// Sys_SteamParseLibraries and its probe helper used to live inside the UNIX-ONLY
// arm of the #if chain below, so on Windows a "steam:Game/dir" spec resolved
// through exactly ONE candidate: <HKCU\SOFTWARE\Valve\Steam\SteamPath>/SteamApps/
// common/<dir>.  A player who keeps Steam on C: and their games on D: -- the
// ordinary case the moment one drive fills up -- got "not found/installed" for a
// game that is plainly installed, and then fs_automount could never mount the
// pack for a map whose missing textures it had correctly diagnosed.  That is the
// single biggest hole in "this needs to work for any random player".
//
// Nothing in the parser was ever unix-specific -- COM_ParseCString, Q_snprintfz,
// strtoul, FS_MallocFile.  Only the existence probe was (`access`), so the probe
// is now portable and both platforms share one parser.
//
// The probe answers two DIFFERENT questions depending on `fname`:
//   non-empty -> "is <basepath>/<fname> a readable FILE".  Sys_FindBaseDirs sniffs
//                gamemodes that way, e.g. "id1/pak0.pak".
//   empty     -> "does the GAMEDIR ITSELF exist", which is what FS_Addon_ResolveEx
//                asks for every fs_addons.txt / mapdeps.txt "steam:Game/dir" line.
//                A directory cannot be VFSOS_Open'd as a file on Windows, so that
//                case uses the same cancel-on-first-entry Sys_EnumerateFiles trick
//                as FS_Addon_MountHD and the _downloads sibling probe.
// Keep the first readable unregistered pack as a fallback while looking for Steam's registered install.
typedef struct {
	unsigned int appid;
	char fallback[MAX_OSPATH];
} steam_install_search_t;

//The guard must match the arms that actually CALL this, not merely "has stdio": the
//bare #else fallback below (Android, SDL-on-Windows, WinRT, Xbox) has a stub
//Sys_SteamDirsWithFile that never touches the parser, and a static function nobody
//references is a -Wunused-function warning on exactly those targets.  Before P182
//these two lived inside the unix arm and so did not exist there at all.
#if !defined(NOSTDIO) && \
	((defined(_WIN32) && !(defined(FTE_SDL)&&!defined(FTE_SDL3)) && !defined(WINRT) && !defined(_XBOX)) || \
	 ((defined(__linux__) || defined(__unix__) || defined(__apple__)) && !defined(ANDROID)))
static int QDECL FS_DirDoesHaveGame(const char *fname, qofs_t fsize, time_t modtime, void *ctx, searchpathfuncs_t *subdir);	//ftesurf (P182): defined further down, next to the other gamedir probes

//libraryfolders.vdf on Windows stores "D:\\SteamLibrary".  COM_ParseCString has
//already turned the escaped pair back into one backslash (common.c, case '\\'),
//but the rest of the engine wants forward slashes -- normalise once here rather
//than at every call site.  Trailing separators are stripped so "D:\\" cannot
//produce a doubled slash further down.  ftesurf (P276) also runs hand-typed
//steam_libraries.txt lines through this, where the backslashes are the user's own.
static void Sys_SteamCleanRoot(char *clean, size_t cleansize, const char *librarypath)
{
	char *s;
	Q_strncpyz(clean, librarypath, cleansize);
	for (s = clean; *s; s++)
		if (*s == '\\')
			*s = '/';
	while (s > clean && s[-1] == '/')
		*--s = 0;
}
//ftesurf (P276): "<root>/<Game>" exists?  `root` is already cleaned.  Split out of
//Sys_SteamLibraryHasFile so an extra root can be probed BOTH as a Steam library
//(root + /steamapps/common) and as the game-folder parent directly.
static qboolean Sys_SteamRootHasFile(char *basepath, int basepathlen, const char *root, const char *steamdir, const char *fname)
{
	vfsfile_t *f;

	Q_snprintfz(basepath, basepathlen, "%s/%s", root, steamdir);

	if (*fname)
	{
		qboolean ok = true;
		f = VFSOS_Open(va("%s/%s", basepath, fname), "rb");
		if (!f)
			return false;
		if (!Q_strcasecmp(COM_GetFileExtension(fname, NULL), ".vpk"))
		{
			// Reject an empty or truncated index without reading the full tree at discovery.
			unsigned int header[3], version, treesize, headersize;
			ok = false;
			if (VFS_READ(f, header, sizeof(header)) == sizeof(header) && LittleLong(header[0]) == 0x55aa1234)
			{
				version = LittleLong(header[1]);
				treesize = LittleLong(header[2]);
				headersize = version == 2 ? 28 : 12;
				ok = (version == 1 || version == 2) && treesize > 1 &&
					VFS_GETLEN(f) >= (qofs_t)headersize + treesize;
			}
		}
		VFS_CLOSE(f);
		return ok;
	}
	//false => the callback cancelled the walk => the directory has >=1 entry => it is there.
	return !Sys_EnumerateFiles(basepath, "*", FS_DirDoesHaveGame, NULL, NULL);
}

static qboolean Sys_SteamManifestDir(const char *library, unsigned int appid, char *dir, size_t dirsize)
{
	char path[MAX_OSPATH], text[8192], key[128], value[MAX_OSPATH], id[32];
	const char *p, *c;
	int len, depth = 1;
	qboolean matches = false;
	vfsfile_t *f;

	Q_snprintfz(path, sizeof(path), "%s/steamapps/appmanifest_%u.acf", library, appid);
	f = VFSOS_Open(path, "rb");
	if (!f)
		return false;
	len = VFS_READ(f, text, sizeof(text) - 1);
	VFS_CLOSE(f);
	if (len <= 0 || len == sizeof(text) - 1)
		return false;
	text[len] = 0;
	*dir = 0;
	Q_snprintfz(id, sizeof(id), "%u", appid);
	p = COM_ParseCString(text, key, sizeof(key), NULL);
	p = COM_ParseCString(p, value, sizeof(value), NULL);
	if (Q_strcasecmp(key, "AppState") || strcmp(value, "{"))
		return false;
	while (p && depth)
	{
		p = COM_ParseCString(p, key, sizeof(key), NULL);
		if (!strcmp(key, "}"))
		{
			depth--;
			continue;
		}
		p = COM_ParseCString(p, value, sizeof(value), NULL);
		if (!strcmp(value, "{"))
			depth++;
		else if (depth == 1 && !Q_strcasecmp(key, "appid"))
			matches = !strcmp(value, id);
		else if (depth == 1 && !Q_strcasecmp(key, "installdir"))
			Q_strncpyz(dir, value, dirsize);
	}
	// The manifest names a single directory below steamapps/common, not a path.
	if (depth || !matches || !*dir || dir[strlen(dir)-1] == '.' || dir[strlen(dir)-1] == ' ')
		return false;
	for (c = dir; *c; c++)
		if (*c == '/' || *c == '\\' || *c == ':' || (unsigned char)*c < ' ')
			return false;
	return true;
}

static qboolean Sys_SteamLibraryHasFile(char *basepath, int basepathlen, const char *librarypath, const char *steamdir, const char *fname, steam_install_search_t *search)
{
	char clean[MAX_OSPATH], common[MAX_OSPATH];

	Sys_SteamCleanRoot(clean, sizeof(clean), librarypath);
	Q_snprintfz(common, sizeof(common), "%s/steamapps/common", clean);
	if (search)
	{
		char install[MAX_OSPATH], gamedir[MAX_OSPATH];
		const char *subdir = strchr(steamdir, '/');
		if (subdir && Sys_SteamManifestDir(clean, search->appid, install, sizeof(install)))
		{
			Q_snprintfz(gamedir, sizeof(gamedir), "%s%s", install, subdir);
			if (Sys_SteamRootHasFile(basepath, basepathlen, common, gamedir, fname))
				return true;
		}
		if (!*search->fallback && Sys_SteamRootHasFile(basepath, basepathlen, common, steamdir, fname))
			Q_strncpyz(search->fallback, basepath, sizeof(search->fallback));
		return false;
	}
	return Sys_SteamRootHasFile(basepath, basepathlen, common, steamdir, fname);
}
static qboolean Sys_SteamParseLibraries(void(*callback)(void*ctx,const char*basepath),void*ctx, char *libraryfile, const char *steamdir, const char *fname, steam_install_search_t *search)
{
	qboolean success = false;
	char key[1024], *end;
	char value[1024];
	char basepath[1024];
	char *lib = libraryfile;
	int depth = 0;
	if (!libraryfile)
		return false;
	lib = COM_ParseCString(lib, key, sizeof(key), NULL);
	lib = COM_ParseCString(lib, value, sizeof(value), NULL);
	if (!strcmp(key, "libraryfolders") && !strcmp(value, "{"))
	{
		depth=1;
		while(lib && !success)
		{
			lib = COM_ParseCString(lib, key, sizeof(key), NULL);
			if (!strcmp(key, "}"))
			{
				if (!--depth)
					break;
				continue;
			}
			lib = COM_ParseCString(lib, value, sizeof(value), NULL);

			if (!strcmp(value, "{"))
				depth++;
			else if (depth == 1 && *key)
			{	//older format...
				strtoul(key, &end, 10);
				if (!*end)
				{
					//okay, its strictly base10
					if (Sys_SteamLibraryHasFile(basepath,sizeof(basepath), value, steamdir,fname,search))
						success = true, callback(ctx, basepath);
				}
			}
			else if (depth == 2 && !strcmp(key, "path"))
			{	//newer format...
				if (Sys_SteamLibraryHasFile(basepath,sizeof(basepath), value, steamdir,fname,search))
					success = true, callback(ctx, basepath);
			}
		}
	}
	FS_FreeFile(libraryfile);
	return success;
}

//=================================================================
//ftesurf (P276): steam_libraries.txt -- the manual override
//=================================================================
// P182 taught the resolver to read libraryfolders.vdf, which covers the ordinary
// multi-drive case: Steam on C:, games on D:.  It does NOT cover the case where
// STEAM ITSELF is somewhere the engine cannot find it, and on Windows that is a
// single point of failure -- Sys_SteamDirsWithFile begins with
// HKCU\SOFTWARE\Valve\Steam\SteamPath and returned false immediately if the key
// was absent, taking the libraryfolders parse with it.  A portable/"no-install"
// Steam, a machine where the games were installed under a different Windows
// user, a Steam that has never been run by the current user, a game folder
// copied off another machine with no Steam behind it at all -- every one of
// those produced "steam game not found/installed" for all three of FTESurf's
// mounts and, worse, silently disarmed fs_automount for every map in
// mapdeps.txt.  Absolute paths in fs_addons.txt fix the first of those and not
// the second, because mapdeps.txt is GENERATED and its specs are steam: forms.
//
// So the override goes where BOTH read it: one list of extra roots, consulted by
// the resolver itself.
//
//   <basedir>/steam_libraries.txt      (beside ftesurf.bat -- the usual place)
//   <binarydir>/steam_libraries.txt    (beside the exe, if that is elsewhere)
//
// One path per line; blank lines and #/// comments ignored.  Each line is tried
// TWO ways, because the two things a player is likely to paste look nothing
// alike and neither is wrong:
//
//   as a Steam LIBRARY root     <line>/steamapps/common/<Game>
//   as the game folder's PARENT <line>/<Game>
//
// The second is what you get from "Browse local files" one level up, and it is
// also the form that works with no Steam at all -- a folder holding copied game
// directories resolves every steam: spec whose game is present in it.
//
// Read with FS_MallocFile(FS_SYSTEM) rather than through the VFS on purpose:
// this runs DURING searchpath construction (FS_RemountAddons is inside the
// rebuild), so the searchpaths cannot be consulted to find it.
#define FS_STEAMLIBS_FILE "steam_libraries.txt"
#define FTESURF_STEAMLIBS 1		//the guard above is long; this records that the helpers below exist

//FTESurf Patch 1636: a listed root that is gone, or one that beats Steam's own copy of a game (Lex, 17 Nov:
//a Windows library on a dirty NTFS drive supplied CS:S over Linux Steam's), warned once per process each.
static qboolean FS_SteamRootLooksReal(const char *root, char *out, size_t outsize);
static qboolean fs_steamlibs_steamonly;	//Sys_SteamExtraRoots answers false: probe Steam's own libraries
static qboolean FS_SteamLibs_FirstTime(const char *kind, const char *key)
{
	char tag[MAX_OSPATH + 8];
	Q_snprintfz(tag, sizeof(tag), "\n%s:%s\n", kind, key);
	if (strstr(fs_steamlibs_seen, tag) || strlen(fs_steamlibs_seen) + strlen(tag) >= sizeof(fs_steamlibs_seen))
		return false;
	Q_strncatz(fs_steamlibs_seen, tag + 1, sizeof(fs_steamlibs_seen));
	return true;
}
static void FS_SteamLibs_Note(const char *text)
{	//the first one wins: the banner has room for one line
	if (!*fs_steamlibs_note.string)
		Cvar_ForceSet(&fs_steamlibs_note, text);
}
//Always fills buf: path, or with fs_hidesyspaths the home folder as ~ (the note reaches the banner,
//screenshots and csprogs). Compared with separators normalised: USERPROFILE has '\\', built paths '/'.
static const char *FS_SteamLibs_Show(const char *path, char *buf, size_t bufsize)
{
	char home[MAX_OSPATH], clean[MAX_OSPATH];
	const char *env;
	size_t l;
#ifdef _WIN32
	env = getenv("USERPROFILE");
#else
	env = getenv("HOME");
#endif
	Q_strncpyz(buf, path, bufsize);
	if (!fs_hidesyspaths.ival || !env || !*env)
		return buf;
	Sys_SteamCleanRoot(home, sizeof(home), env);
	Sys_SteamCleanRoot(clean, sizeof(clean), path);
	l = strlen(home);
#ifdef _WIN32
	if (l > 2 && !Q_strncasecmp(clean, home, l) && (!clean[l] || clean[l] == '/'))
#else
	if (l > 1 && !strncmp(clean, home, l) && (!clean[l] || clean[l] == '/'))
#endif
		Q_snprintfz(buf, bufsize, "~%s", clean + l);
	return buf;
}
static qboolean FS_SteamSameDir(const char *a, const char *b)
{
	char ca[MAX_OSPATH], cb[MAX_OSPATH];
#ifndef _WIN32
	char *ra = realpath(a, NULL), *rb = realpath(b, NULL);
	qboolean same = ra && rb && !strcmp(ra, rb);
	free(ra);
	free(rb);
	if (same)
		return true;
#endif
	Sys_SteamCleanRoot(ca, sizeof(ca), a);
	Sys_SteamCleanRoot(cb, sizeof(cb), b);
	return !Q_strcasecmp(ca, cb);
}
static void FS_SteamLibs_CheckRoot(const char *root)
{
	char probe[MAX_OSPATH], shown[MAX_OSPATH];
	const char *s;
	if (!FS_SteamLibs_FirstTime("root", root) || FS_SteamRootLooksReal(root, probe, sizeof(probe)))
		return;
	s = FS_SteamLibs_Show(root, shown, sizeof(shown));
	Con_Printf(CON_WARNING"%s lists \"%s\", which is missing or empty (a drive that is not mounted?), so it is skipped. "
		"^2fs_steamlibs remove %s^7 drops the line.\n", FS_STEAMLIBS_FILE, s, s);
	FS_SteamLibs_Note(va("%s lists %s, which is missing. Console: fs_steamlibs", FS_STEAMLIBS_FILE, s));
}
static void FS_SteamLibs_CheckShadow(const char *root, const char *gamedir, const char *steamdir, const char *fname)
{
	char own[MAX_OSPATH], shown[3][MAX_OSPATH];
	const char *sroot;
	if (fs_steamlibs_steamonly || !FS_SteamLibs_FirstTime("game", steamdir))
		return;
	fs_steamlibs_steamonly = true;
	*own = 0;
	Sys_SteamHasFile(own, sizeof(own), steamdir, fname);
	fs_steamlibs_steamonly = false;
	if (!*own || FS_SteamSameDir(own, gamedir))
		return;
	sroot = FS_SteamLibs_Show(root, shown[2], sizeof(shown[2]));
	Con_Printf(CON_WARNING"%s: using %s from %s, not Steam's own copy at %s. "
		"If that library is an old install, type ^2fs_steamlibs remove %s^7 then fs_restart.\n",
		steamdir, FS_SteamLibs_Show(gamedir, shown[0], sizeof(shown[0])), FS_STEAMLIBS_FILE,
		FS_SteamLibs_Show(own, shown[1], sizeof(shown[1])), sroot);
	Q_strncpyz(own, steamdir, sizeof(own));
	if (strchr(own, '/'))
		*strchr(own, '/') = 0;	//"Counter-Strike Source/cstrike" -> the game's name
	FS_SteamLibs_Note(va("%s is read from %s (%s), not Steam's own copy. Console: fs_steamlibs", own, sroot, FS_STEAMLIBS_FILE));
}

//probe one root both ways.  `basepath` receives the resolved game dir on success.
static qboolean Sys_SteamRootHasGame(char *basepath, int basepathlen, const char *root, const char *steamdir, const char *fname)
{
	char clean[MAX_OSPATH];

	if (Sys_SteamLibraryHasFile(basepath, basepathlen, root, steamdir, fname, NULL))
		return true;

	Sys_SteamCleanRoot(clean, sizeof(clean), root);
	return Sys_SteamRootHasFile(basepath, basepathlen, clean, steamdir, fname);
}
static qboolean Sys_SteamExtraRootsFile(void(*callback)(void*ctx,const char*basepath),void*ctx, char *listfile, const char *steamdir, const char *fname)
{
	char basepath[MAX_OSPATH];
	char *line, *nl, *e;

	if (!listfile)
		return false;
	for (line = listfile; line && *line; line = nl)
	{
		nl = strchr(line, '\n');
		if (nl)
			*nl++ = 0;
		while (*line == ' ' || *line == '\t' || *line == '\r')
			line++;
		for (e = line + strlen(line); e > line && (e[-1]==' '||e[-1]=='\t'||e[-1]=='\r'||e[-1]=='"'); )
			*--e = 0;
		while (*line == '"')
			memmove(line, line+1, strlen(line));	//a pasted Windows path often arrives quoted
		if (!*line || *line == '#' || (line[0]=='/' && line[1]=='/'))
			continue;

		FS_SteamLibs_CheckRoot(line);
		if (Sys_SteamRootHasGame(basepath,sizeof(basepath), line, steamdir, fname))
		{
			FS_SteamLibs_CheckShadow(line, basepath, steamdir, fname);
			callback(ctx, basepath);
			FS_FreeFile(listfile);
			return true;
		}
	}
	FS_FreeFile(listfile);
	return false;
}
//The two places the override may live, by index.  Neither base is guaranteed to
//carry (or to lack) a trailing separator -- com_gamepath has one here and
//host_parms.binarydir always does -- so join defensively: this path gets PRINTED
//by fs_steamlibs and "C:\FTESurf//steam_libraries.txt" reads as a bug even though
//Windows opens it fine.  Returns false when the candidate does not apply.
static qboolean FS_SteamLibsFilePath(char *out, size_t outsize, int idx)
{
	const char *base = idx ? host_parms.binarydir : com_gamepath;
	size_t l;
	if (!base || !*base)
		return false;
	Q_strncpyz(out, base, outsize);
	l = strlen(out);
	if (l && out[l-1] != '/' && out[l-1] != '\\')
		Q_strncatz(out, "/", outsize);
	Q_strncatz(out, FS_STEAMLIBS_FILE, outsize);
	return true;
}
static qboolean Sys_SteamExtraRoots(void(*callback)(void*ctx,const char*basepath),void*ctx, const char *steamdir, const char *fname)
{
	char p[MAX_OSPATH], prev[MAX_OSPATH];
	int idx;

	*prev = 0;
	if (fs_steamlibs_steamonly)
		return false;
	for (idx = 0; idx < 2; idx++)
	{
		if (!FS_SteamLibsFilePath(p, sizeof(p), idx))
			continue;
		if (!Q_strcasecmp(p, prev))
			continue;	//an ordinary install has the exe in the basedir; do not read it twice
		Q_strncpyz(prev, p, sizeof(prev));
		if (Sys_SteamExtraRootsFile(callback,ctx, FS_MallocFile(p, FS_SYSTEM, NULL), steamdir, fname))
			return true;
	}
	return false;
}
#endif

static qboolean Sys_SteamDirsWithFileEx(const char *steamdir, const char *fname, void(*callback)(void*ctx,const char*basepath),void*ctx, steam_install_search_t *search);
static qboolean Sys_SteamDirsWithFile(const char *steamdir, const char *fname, void(*callback)(void*ctx,const char*basepath),void*ctx)
{
	return Sys_SteamDirsWithFileEx(steamdir, fname, callback, ctx, NULL);
}

#ifdef NOSTDIO
static qboolean Sys_DoDirectoryPrompt(char *basepath, size_t basepathsize, const char *poshname, const char *savedname)
{
	return false;
}
static void Sys_FindBaseDirs(const char *poshname, const char *gamename, void (*callback) (void *ctx, const char *basepath), void *ctx)
{
}
static qboolean Sys_SteamDirsWithFileEx(const char *steamdir, const char *fname, void(*callback)(void*ctx,const char*basepath),void*ctx, steam_install_search_t *search)
{
	return false;
}
#elif defined(_WIN32) && !(defined(FTE_SDL)&&!defined(FTE_SDL3)) && !defined(WINRT) && !defined(_XBOX)
#include "winquake.h"
#ifdef MINGW
#define byte BYTE	//some versions of mingw headers are broken slightly. this lets it compile.
#endif
static qboolean Sys_SteamDirsWithFileEx(const char *steamdir, const char *fname, void(*callback)(void*ctx,const char*basepath),void*ctx, steam_install_search_t *search)
{
	char steampath[MAX_OSPATH], basepath[MAX_OSPATH], libdirs[MAX_OSPATH];

	if (!search && Sys_SteamExtraRoots(callback, ctx, steamdir, fname))
		return true;
	if (!FS_SteamClientRoot(steampath, sizeof(steampath)))
		return false;
	if (Sys_SteamLibraryHasFile(basepath, sizeof(basepath), steampath, steamdir, fname, search))
	{
		callback(ctx, basepath);
		return true;
	}

	// Both layouts are in use. The default library above is only one candidate.
	Q_snprintfz(libdirs, sizeof(libdirs), "%s/steamapps/libraryfolders.vdf", steampath);
	if (Sys_SteamParseLibraries(callback, ctx, FS_MallocFile(libdirs, FS_SYSTEM, NULL), steamdir, fname, search))
		return true;
	Q_snprintfz(libdirs, sizeof(libdirs), "%s/config/libraryfolders.vdf", steampath);
	return Sys_SteamParseLibraries(callback, ctx, FS_MallocFile(libdirs, FS_SYSTEM, NULL), steamdir, fname, search);
}

#ifdef HAVE_CLIENT
static INT CALLBACK StupidBrowseCallbackProc(HWND hwnd, UINT uMsg, LPARAM lp, LPARAM pData) 
{	//'stolen' from microsoft's knowledge base.
	//required to work around microsoft being annoying.
	wchar_t szDir[MAX_PATH];
	wchar_t *foo;
	switch(uMsg) 
	{
	case BFFM_INITIALIZED: 
		if (GetCurrentDirectoryW(sizeof(szDir)/sizeof(TCHAR), szDir))
		{
//			foo = strrchr(szDir, '\\');
//			if (foo)
//				*foo = 0;
//			foo = strrchr(szDir, '\\');
//			if (foo)
//				*foo = 0;
			SendMessageW(hwnd, BFFM_SETSELECTION, TRUE, (LPARAM)szDir);
		}
		break;
	case BFFM_VALIDATEFAILEDW:
		break;	//FIXME: validate that the gamedir contains what its meant to
	case BFFM_SELCHANGED: 
		if (SHGetPathFromIDListW((LPITEMIDLIST) lp, szDir))
		{
			wchar_t statustxt[MAX_OSPATH];
			while((foo = wcschr(szDir, '\\')))
				*foo = '/';
			if (pData)
				_snwprintf(statustxt, countof(statustxt), L"%s/%s", szDir, pData);
			else
				_snwprintf(statustxt, countof(statustxt), L"%s", szDir);
			statustxt[countof(statustxt)-1] = 0;	//ms really suck.
			SendMessageW(hwnd,BFFM_SETSTATUSTEXT,0,(LPARAM)statustxt);
		}
		break;
	}
	return 0;
}
#ifdef FTE_SDL3
#include <SDL3/SDL.h>
#else
int MessageBoxU(HWND hWnd, char *lpText, char *lpCaption, UINT uType);
#endif
#endif

qboolean Sys_DoDirectoryPrompt(char *basepath, size_t basepathsize, const char *poshname, const char *savedname)
{
#ifdef HAVE_CLIENT
	wchar_t resultpath[MAX_OSPATH];
	wchar_t title[MAX_OSPATH];
	BROWSEINFOW bi;
	LPITEMIDLIST il;
	memset(&bi, 0, sizeof(bi));
	bi.hwndOwner = mainwindow; //note that this is usually still null
	bi.pidlRoot = NULL;
	GetCurrentDirectoryW(sizeof(resultpath)-1, resultpath);
	bi.pszDisplayName = resultpath;

	widen(resultpath, sizeof(resultpath), poshname);
	_snwprintf(title, countof(title), L"Please locate your existing %s installation", resultpath);

#ifndef FTE_SDL
	//force mouse to deactivate, so that we can actually see it.
	INS_UpdateGrabs(false, false);
#endif

	bi.lpszTitle = title;

	bi.ulFlags = BIF_RETURNONLYFSDIRS|BIF_STATUSTEXT;
	bi.lpfn = StupidBrowseCallbackProc;
	bi.lParam = 0;//(LPARAM)poshname;
	bi.iImage = 0;

	il = SHBrowseForFolderW(&bi);
	if (il)
	{
		SHGetPathFromIDListW(il, resultpath);
		CoTaskMemFree(il);
		narrowen(basepath, basepathsize, resultpath);
		if (savedname)
		{
#ifdef FTE_SDL
			extern SDL_Window *sdlwindow;
			SDL_MessageBoxButtonData buttons[] = {
				{SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Preserve"},
				{SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 2, "Ask Later"},
			};
			int button=0;
			struct SDL_MessageBoxData mbdata;
			memset(&mbdata, 0, sizeof(mbdata));
			mbdata.window = sdlwindow;
			mbdata.title = "Save Instaltion path";
			mbdata.message = va("Would you like to save the location of %s as:\n%s", poshname, basepath);
			mbdata.numbuttons = countof(buttons);
			mbdata.buttons = buttons;
			if (SDL_ShowMessageBox(&mbdata, &button) && button==1)
#else
			if (MessageBoxU(mainwindow, va("Would you like to save the location of %s as:\n%s", poshname, basepath), "Save Instaltion path", MB_YESNO|MB_DEFBUTTON2) == IDYES)
#endif
				MyRegSetValue(HKEY_CURRENT_USER, "SOFTWARE\\" FULLENGINENAME "\\GamePaths", savedname, REG_SZ, basepath, strlen(basepath));
		}
		return true;
	}
#endif
	return false;
}

DWORD GetFileAttributesU(const char * lpFileName)
{
	wchar_t wide[MAX_OSPATH];
	widen(wide, sizeof(wide), lpFileName);
	return GetFileAttributesW(wide);
}
static void Sys_FindBaseDirs(const char *poshname, const char *gamename, void (*callback) (void *ctx, const char *basepath), void *ctx)
{
#ifndef INVALID_FILE_ATTRIBUTES
	#define INVALID_FILE_ATTRIBUTES ((DWORD)-1)
#endif
	char basepath[MAX_OSPATH];

	//first, try and find it in our game paths location
	if (MyRegGetStringValue(HKEY_CURRENT_USER, "SOFTWARE\\" FULLENGINENAME "\\GamePaths", gamename, basepath, sizeof(basepath)))
	{
		if (GetFileAttributesU(basepath) != INVALID_FILE_ATTRIBUTES)
		{
			callback(ctx, basepath);
			return;
		}
	}

	if (!strcmp(gamename, "quake_rerel"))
		Sys_SteamDirsWithFile("Quake/rerelease", "id1/pak0.pak", callback,ctx);
	else if (!strcmp(gamename, "quake") || !strcmp(gamename, "afterquake") || !strcmp(gamename, "netquake") || !strcmp(gamename, "spasm") || !strcmp(gamename, "fitz") || !strcmp(gamename, "tenebrae"))
	{
		char *prefix[] =
		{
			"c:/quake/",						//quite a lot of people have it in c:\quake, as that's the default install location from the quake cd.
			"c:/games/quake/",					//personally I use this

			"c:/nquake/",						//nquake seems to have moved out of programfiles now. woo.
#ifdef _WIN64
			//quite a few people have nquake installed. FIXME: we need to an api function to read the directory for non-english-windows users.
			va("%s/nQuake/", getenv("%ProgramFiles(x86)%")),	//64bit builds should look in both places
			va("%s/nQuake/", getenv("%ProgramFiles%")),			//
#else
			va("%s/nQuake/", getenv("%ProgramFiles%")),			//32bit builds will get the x86 version anyway.
#endif
			NULL
		};
		int i;

		//try and find it via steam
		//reads HKEY_LOCAL_MACHINE\SOFTWARE\Valve\Steam\InstallPath
		//append SteamApps\common\quake
		//use it if we find winquake.exe there
		if (Sys_SteamDirsWithFile("quake", "Winquake.exe", callback,ctx))
			callback(ctx, basepath);	//oh good, they have it.

		//check various 'unadvertised' paths. it might be there too.
		for (i = 0; prefix[i]; i++)
		{
			char syspath[MAX_OSPATH];
			Q_snprintfz(syspath, sizeof(syspath), "%sid1/pak0.pak", prefix[i]);
			if (GetFileAttributesU(syspath) != INVALID_FILE_ATTRIBUTES)
			{
				Q_strncpyz(basepath, prefix[i], sizeof(basepath));
				callback(ctx, basepath);
				continue;
			}
			Q_snprintfz(syspath, sizeof(syspath), "%squake.exe", prefix[i]);
			if (GetFileAttributesU(syspath) != INVALID_FILE_ATTRIBUTES)
			{
				Q_strncpyz(basepath, prefix[i], sizeof(basepath));
				callback(ctx, basepath);
				continue;
			}
		}
	}

	else if (!strcmp(gamename, "quake2"))
	{
		//look for HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows\CurrentVersion\App Paths\Quake2_exe\Path
		if (MyRegGetStringValue(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\Quake2_exe", "Path", basepath, sizeof(basepath)))
		{
			if (GetFileAttributesU(va("%s/quake2.exe", basepath)) != INVALID_FILE_ATTRIBUTES)
				callback(ctx, basepath);
		}

		if (Sys_SteamDirsWithFile("quake 2", "quake2.exe", callback,ctx))
			callback(ctx, basepath);
	}

	else if (!strcmp(gamename, "et"))
	{
		//reads HKEY_LOCAL_MACHINE\SOFTWARE\Activision\Wolfenstein - Enemy Territory
		if (MyRegGetStringValue(HKEY_LOCAL_MACHINE, "SOFTWARE\\Activision\\Wolfenstein - Enemy Territory", "InstallPath", basepath, sizeof(basepath)))
		{
//			if (GetFileAttributesU(va("%s/ET.exe", basepath) != INVALID_FILE_ATTRIBUTES)
//				...
			callback(ctx, basepath);
		}
	}

	else if (!strcmp(gamename, "quake3"))
	{
		//reads HKEY_LOCAL_MACHINE\SOFTWARE\id\Quake III Arena\InstallPath
		if (MyRegGetStringValue(HKEY_LOCAL_MACHINE, "SOFTWARE\\id\\Quake III Arena", "InstallPath", basepath, sizeof(basepath)))
		{
			if (GetFileAttributesU(va("%s/quake3.exe", basepath)) != INVALID_FILE_ATTRIBUTES)
				callback(ctx, basepath);
		}

		if (Sys_SteamDirsWithFile("quake 3 arena", "quake3.exe", callback,ctx))
			callback(ctx, basepath);
	}

	else if (!strcmp(gamename, "wop"))
	{
		if (MyRegGetStringValue(HKEY_LOCAL_MACHINE, "SOFTWARE\\World Of Padman", "Path", basepath, sizeof(basepath)))
			callback(ctx, basepath);
	}

/*
	else if (!strcmp(gamename, "d3"))
	{
		//reads HKEY_LOCAL_MACHINE\SOFTWARE\id\Doom 3\InstallPath
		if (MyRegGetStringValue(HKEY_LOCAL_MACHINE, L"SOFTWARE\\id\\Doom 3", "InstallPath", basepath, sizeof(basepath)))
			callback(ctx, basepath);
	}
*/

	else if (!strcmp(gamename, "hexen2") || !strcmp(gamename, "h2mp"))
	{
		//append SteamApps\common\hexen 2
		if (Sys_SteamDirsWithFile("hexen 2", "glh2.exe", callback,ctx))
			callback(ctx, basepath);
	}
}
#else
#if (defined(__linux__) || defined(__unix__) || defined(__apple__)) && !defined(ANDROID)
#include <sys/stat.h>

//ftesurf (P182): Sys_SteamLibraryHasFile and Sys_SteamParseLibraries used to be defined
//here, unix-only.  They are now shared with the Win32 branch and live above the whole
//#if chain; the probe no longer uses `access` so it builds on both.  See the P182 block.
//ftesurf (P276): where to look for a libraryfolders.vdf, relative to $HOME.  The
//first two are what was here before; the rest are what real machines use -- the
//flatpak build lives under .var/app, .steam/root is the usual symlink, and macOS
//puts it in Library/Application Support.  Steam keeps a copy of the vdf in BOTH
//steamapps/ and config/ and keeps both current, so probe both (plus the legacy
//capitalised SteamApps, which the second line here used to spell that way and
//which still matters on a case-sensitive filesystem).  Each miss is one failed
//open, so the whole table costs nothing when the first entry hits.
//ftesurf (P386): + Canonical's Steam snap (its HOME is ~/snap/steam/common), Debian's
//steam-installer without the ~/.steam/steam symlink, and $XDG_DATA_HOME/Steam.
//Returns 1 with a candidate in `out`, 0 for an index with none (no $HOME), -1 past the end.
static int Sys_SteamVdfPath(unsigned int idx, char *out, size_t outsize)
{
	static const char *steamhomes[] = {
		".steam/steam",
		".local/share/Steam",
		".steam/root",
		".var/app/com.valvesoftware.Steam/.local/share/Steam",
		"snap/steam/common/.local/share/Steam",
		"snap/steam/common/.steam/steam",
		".steam/debian-installation",
		"Library/Application Support/Steam",
	};
	static const char *steamsubs[] = {"steamapps", "config", "SteamApps"};
	const unsigned int nh = countof(steamhomes), ns = countof(steamsubs);
	const char *home = getenv("HOME"), *xdg = getenv("XDG_DATA_HOME");

	if (idx < nh*ns)
	{
		if (!home || !*home)
			return 0;
		Q_snprintfz(out, outsize, "%s/%s/%s/libraryfolders.vdf", home, steamhomes[idx/ns], steamsubs[idx%ns]);
		return 1;
	}
	idx -= nh*ns;
	if (idx < ns)
	{
		if (!xdg || !*xdg)
			return 0;
		Q_snprintfz(out, outsize, "%s/Steam/%s/libraryfolders.vdf", xdg, steamsubs[idx]);
		return 1;
	}
	return -1;
}
#define FTESURF_STEAMVDF 1	//fs_steamlibs lists these candidates
static qboolean Sys_SteamDirsWithFileEx(const char *steamdir, const char *fname, void(*callback)(void*ctx,const char*basepath),void*ctx, steam_install_search_t *search)
{
	char libdirs[MAX_OSPATH];
	unsigned int i;
	int r;

	if (!search && Sys_SteamExtraRoots(callback, ctx, steamdir, fname))
		return true;

	for (i = 0; (r = Sys_SteamVdfPath(i, libdirs, sizeof(libdirs))) >= 0; i++)
		if (r && Sys_SteamParseLibraries(callback, ctx, FS_MallocFile(libdirs, FS_SYSTEM, NULL), steamdir, fname, search))
			return true;
	return false;
}
#else
static qboolean Sys_SteamDirsWithFileEx(const char *steamdir, const char *fname, void(*callback)(void*ctx,const char*basepath),void*ctx, steam_install_search_t *search)
{
	return false;
}
#endif

#if defined(HAVE_CLIENT) //this is *really* unfortunate, but doing this crashes the browser
static qboolean Sys_DoDirectoryPrompt(char *basepath, size_t basepathsize, const char *poshname, const char *savedname)
{
	return false;
}
//#define Sys_DoDirectoryPrompt(bp,bps,game,savename) false
#endif

#if (defined(__linux__) || defined(__unix__) || defined(__apple__)) && !defined(ANDROID)
static void Sys_XDGHasDirectory(const char *gamename, void (*callback) (void *ctx, const char *basepath), void *ctx)
{	//returns true if the gamedir can be found, and fills in the basepath.
	struct stat sb;
	const char *dirs = getenv("XDG_DATA_DIRS");
	char dir[MAX_OSPATH];
	char basedir[MAX_OSPATH];
	int m;
	struct
	{
		const char *pregame;
		const char *postgame;
	} fixups[] = {
		{"games/",	""},		//debian likes extra subdirs.
		{"",		""},
		{"games/",	"-demo"},	//and demos sometimes get extra postfixes. its annoying.
		{"",		"-demo"},
	};
	if (!dirs||!*dirs)
		dirs = "/usr/local/share:/usr/share";

	while (dirs && *dirs)
	{
		dirs = COM_ParseStringSetSep(dirs, ':', dir, sizeof(dir));

		for (m = 0; m < countof(fixups); m++)
		{
			if (Q_snprintfz(basedir,sizeof(basedir), "%s/%s%s%s/", dir, fixups[m].pregame, gamename, fixups[m].postgame))
				continue;	//overflow.
			if (stat(basedir, &sb) == 0)
			{
				if (S_ISDIR(sb.st_mode))
					callback(ctx, basedir);
			}
		}
	}
}
#else
static void Sys_XDGHasDirectory(const char *gamename, void (*callback) (void *ctx, const char *basepath), void *ctx)
{
}
#endif

static void Sys_FindBaseDirs(const char *poshname, const char *gamename, void (*callback) (void *ctx, const char *basepath), void *ctx)
{
	if (!*gamename)
	{
#ifdef GAME_SHORTNAME
		gamename = GAME_SHORTNAME;	//just a paranoia fallback, shouldn't be needed, but we ARE a whatever-this-is engine.
#else
		gamename = "quake";	//just a paranoia fallback, shouldn't be needed, but we ARE a quake engine.
#endif
	}

	if (!strcmp(gamename, "quake_rerel"))
	{
		Sys_SteamDirsWithFile("Quake/rerelease", "id1/pak0.pak", callback,ctx);
	}
	else if (!strcmp(gamename, "quake") || !strcmp(gamename, "afterquake") || !strcmp(gamename, "netquake") || !strcmp(gamename, "spasm") || !strcmp(gamename, "fitz") || !strcmp(gamename, "tenebrae"))
	{
		if (!Sys_SteamDirsWithFile("Quake", "Id1/PAK0.PAK", callback,ctx))	//dos legacies need to die.
		if (!Sys_SteamDirsWithFile("Quake", "id1/PAK0.PAK", callback,ctx))	//dos legacies need to die.
			Sys_SteamDirsWithFile("Quake", "id1/pak0.pak", callback,ctx);	//people may have tried to sanitise it already.

		if (strcmp(gamename, "quake"))
		{
			Sys_XDGHasDirectory(gamename, callback,ctx);
			gamename = "quake";	//clean up aliases.
		}
	}
	else if (!strcmp(gamename, "quake2"))
	{
		Sys_SteamDirsWithFile("quake 2", "baseq2/pak0.pak", callback,ctx);
	}
	else if (!strcmp(gamename, "hexen2") || !strcmp(gamename, "h2mp") || !strcmp(gamename, "portals"))
	{
		Sys_SteamDirsWithFile("hexen 2", "data/pak0.pak", callback,ctx);

		if (strcmp(gamename, "hexen2"))
		{
			Sys_XDGHasDirectory(gamename, callback,ctx);
			gamename = "hexen2";	//clean up aliases.
		}
	}

	Sys_XDGHasDirectory(gamename, callback,ctx);
}
#endif

struct sys_findgamedata_ctx_s
{
	char *basepath;
	int basepathlen;
	qboolean found;
};
static void Sys_FoundGameData (void *vctx, const char *basepath)
{
	struct sys_findgamedata_ctx_s *ctx = vctx;
	if (ctx->found)	//use the first, not last.
		return;
	if (strlen(basepath) >= ctx->basepathlen)
		return; //too long... just bail.
	ctx->found = true;
	Q_strncpyz(ctx->basepath, basepath, ctx->basepathlen);
}
static qboolean Sys_FindGameData(const char *poshname, const char *gamename, char *basepath, int basepathlen, qboolean allowprompts)
{
	struct sys_findgamedata_ctx_s ctx = {basepath, basepathlen, false};
	Sys_FindBaseDirs(poshname, gamename, Sys_FoundGameData,&ctx);

#if defined(HAVE_CLIENT) //this is *really* unfortunate, but doing this crashes the browser
	if (!ctx.found && allowprompts && poshname && *gamename && !COM_CheckParm("-manifest"))
	{
		if (Sys_DoDirectoryPrompt(basepath,basepathlen, poshname, gamename))
			return true;
	}
#endif
	return ctx.found;
}
static qboolean Sys_SteamHasFile(char *steambasedir,size_t steambasedirsize, const char *steamdir, const char *fname)
{
	struct sys_findgamedata_ctx_s ctx = {steambasedir, steambasedirsize, false};
	enum { CSGO_BETA, CSGO_LEGACY };
	static const struct {
		const char *dir, *pack;
		unsigned int appid;
	} games[] = {
		[CSGO_BETA] = {"Counter-Strike Global Offensive/csgo", "pak01_dir.vpk", 730},
		[CSGO_LEGACY] = {"csgo legacy/csgo", "pak01_dir.vpk", 4465480},
		{"Counter-Strike Source/cstrike", "cstrike_pak_dir.vpk", 240},
		{"Team Fortress 2/tf", "tf2_misc_dir.vpk", 440},
		{"Portal/portal", "portal_pak_dir.vpk", 400},
		{"Portal 2/portal2", "pak01_dir.vpk", 620},
		{"Momentum Mod Playtest/mount", "hl2_dir.vpk", 1802710},
		{"Momentum Mod Playtest/momentum", "gameinfo.txt", 1802710},
	};
	size_t i;
	for (i = 0; i < countof(games); i++)
	{
		int other;
		const char *pack = games[i].pack;
		if (Q_strcasecmp(steamdir, games[i].dir) || (*fname && Q_strcasecmp(fname, pack)))
			continue;
		steam_install_search_t search = {games[i].appid, ""};
		other = i == CSGO_BETA ? CSGO_LEGACY : i == CSGO_LEGACY ? CSGO_BETA : -1;
#ifdef FTESURF_STEAMLIBS
		// Deliberate library overrides still win, but must contain the requested pack.
		if (Sys_SteamExtraRoots(Sys_FoundGameData, &ctx, games[i].dir, pack) ||
			(other >= 0 && Sys_SteamExtraRoots(Sys_FoundGameData, &ctx, games[other].dir, pack)))
			return ctx.found;
#endif
		if (Sys_SteamDirsWithFileEx(games[i].dir, pack, Sys_FoundGameData, &ctx, &search))
			return ctx.found;
		if (other >= 0)
		{
			// Both legacy layouts satisfy the same map dependency. Look for either
			// registered install before falling back to a copied folder.
			search.appid = games[other].appid;
			if (Sys_SteamDirsWithFileEx(games[other].dir, pack, Sys_FoundGameData, &ctx, &search))
				return ctx.found;
		}
		if (*search.fallback)
			Sys_FoundGameData(&ctx, search.fallback);
		return ctx.found;
	}
	//FTESurf Patch 1625: a game folder left by an uninstall or a library move (cfg/, download/, custom/) passed the
	//bare-folder test and beat the real install in a later library. First ask for the game's own gameinfo.txt
	//(Source) or liblist.gam (GoldSrc); the bare folder stays the fallback.
	if (!*fname)
	{
		static const char *markers[] = {"gameinfo.txt", "liblist.gam"};
		size_t m;
		for (m = 0; m < countof(markers); m++)
			if (Sys_SteamDirsWithFile(steamdir, markers[m], Sys_FoundGameData, &ctx))
				return ctx.found;
	}
	return Sys_SteamDirsWithFile(steamdir, fname, Sys_FoundGameData,&ctx);
}

static void FS_FreePaths(void)
{
	searchpath_t *next;
	FS_FlushFSHashReally(true);

	/* ftesurf (P184): every searchpath is about to go, and FS_RemountAddons will put
	the fs_addons.txt ones back on the way out of the rebuild.  Anything still recorded
	as "automounted, ours to drop" would then be naming a pack that is now a permanent
	mount, and the next map would unmount the user's game.  Forget it all instead. */
	FS_AutoMount_Forget();

	/* ftesurf (P186): likewise for the asset-cache harvest. Its name set is only meaningful
	while the searchpaths it was collected from are still mounted -- FS_Cache_CopySome
	re-locates each name and requires SPF_HARVEST -- and every searchpath is about to be freed.
	Dropping it means an fs_restart mid-map loses that map's harvest, which costs one more
	visit and cannot produce a manifest claiming files that were never written. */
	FS_Cache_Forget();

	//
	// free up any current game dir info
	//
	while (com_searchpaths)
	{
		com_searchpaths->handle->ClosePath(com_searchpaths->handle);
		next = com_searchpaths->next;
		Z_Free (com_searchpaths);
		com_searchpaths = next;
	}
	//Patch 388: FS_GAMEONLY opens (every log line) go straight through these; a print between
	//here and the next FS_ReloadPackFilesFlags (FS_ChangeGame, a plugin closing after FS_Shutdown)
	//would write through freed searchpaths.
	gameonly_homedir = gameonly_gamedir = NULL;

	com_fschanged = true;


	if (filesystemhash.numbuckets)
	{
		BZ_Free(filesystemhash.bucket);
		filesystemhash.bucket = NULL;
		filesystemhash.numbuckets = 0;
	}

	FS_Manifest_Free(fs_manifest);
	fs_manifest = NULL;
}
void FS_Shutdown(void)
{
	if (!fs_thread_mutex)
		return;

	Mods_FlushModList();

#ifdef PACKAGEMANAGER
	PM_ManifestChanged(NULL);
#endif
	FS_FreePaths();
	Sys_DestroyMutex(fs_thread_mutex);
	fs_thread_mutex = NULL;

	Cvar_SetEngineDefault(&fs_gamename, NULL);
	Cvar_SetEngineDefault(&com_protocolname, NULL);
}

//returns false if the directory is not suitable.
//returns true if it contains a known package. if we don't actually know of any packages that it should have, we just have to assume that its okay.
qboolean FS_DirHasAPackage(char *basedir, ftemanifest_t *man)
{
	qboolean defaultret = true;
	int j;
	vfsfile_t *f;

	f = VFSOS_Open(va("%sdefault.fmf", basedir), "rb");
	if (f)
	{
		VFS_CLOSE(f);
		return true;
	}

	for (j = 0; j < sizeof(fs_manifest->package) / sizeof(fs_manifest->package[0]); j++)
	{
		if (!man->package[j].path)
			continue;
		defaultret = false;

		f = VFSOS_Open(va("%s%s", basedir, man->package[j].path), "rb");
		if (f)
		{
			VFS_CLOSE(f);
			return true;
		}
	}
	return defaultret;
}

//false stops the search (and returns that value to FS_DirHasGame)
static int QDECL FS_DirDoesHaveGame(const char *fname, qofs_t fsize, time_t modtime, void *ctx, searchpathfuncs_t *subdir)
{
	return false;
}

//just check each possible file, see if one is there.
static qboolean FS_DirHasGame(const char *basedir, int gameidx)
{
	int j;
#if defined(_WIN32) || defined(NOSTDIO) || !defined(_POSIX_C_SOURCE)
#else
	char realpath[MAX_OSPATH];
#endif
	char cached[MAX_OSPATH];

	//none listed, just assume its correct.
	if (!gamemode_info[gameidx].auniquefile[0])
		return true;

	for (j = 0; j < 4; j++)
	{
		if (!gamemode_info[gameidx].auniquefile[j])
			continue;	//no more
#if defined(_WIN32) || defined(NOSTDIO) || !defined(_POSIX_C_SOURCE)	//systems that lack a working 'access' function.
		if (!Sys_EnumerateFiles(basedir, gamemode_info[gameidx].auniquefile[j], FS_DirDoesHaveGame, NULL, NULL))
			return true;	//search was cancelled by the callback, so it actually got called.
#else
		if (FS_FixupFileCase(realpath, sizeof(realpath), basedir, gamemode_info[gameidx].auniquefile[j], false) && access(realpath, R_OK) == 0)
			return true;	//something readable.
#endif

		//gah, just try a wildcard for hashes.
		if (FS_GenCachedPakName(gamemode_info[gameidx].auniquefile[j], NULL, cached,sizeof(cached)))
		{
			Q_strncatz(cached, ".*", sizeof(cached));
			if (!Sys_EnumerateFiles(basedir, cached, FS_DirDoesHaveGame, NULL, NULL))
				return true;	//search was cancelled by the callback, so it actually got called.
		}
	}
	return false;
}

//check em all
static int FS_IdentifyDefaultGameFromDir(const char *basedir)
{
	int i;
	for (i = 0; gamemode_info[i].argname; i++)
	{
		if (FS_DirHasGame(basedir, i))
			return i;
	}
	return -1;
}

//attempt to work out which game we're meant to be trying to run based upon a few things
//1: fs_changegame console command override. fixme: needs to cope with manifests too.
//2: -quake3 (etc) argument implies that the user wants to run quake3.
//3: otherwise if we are ftequake3.exe then we try to run quake3.
//4: identify characteristic files within the working directory (like id1/pak0.pak implies we're running quake)
//5: check where the exe actually is instead of simply where we're being run from.
//6: try the homedir, just in case.
//7: fallback to prompting. just returns -1 here.
//if autobasedir is not set, block gamedir changes/prompts.
static int FS_IdentifyDefaultGame(char *newbase, int sizeof_newbase, qboolean fixedbase)
{
	int i;
	int gamenum = -1;

	//use the game based on an exe name over the filesystem one (could easily have multiple fs path matches).
	if (gamenum == -1)
	{
		char *ev, *v0 = COM_SkipPath(com_argv[0]);
		for (i = 0; gamemode_info[i].argname; i++)
		{
			if (!gamemode_info[i].exename)
				continue;
			ev = strstr(v0, gamemode_info[i].exename);
			if (ev && (!strchr(ev, '\\') && !strchr(ev, '/')))
				gamenum = i;
		}
	}

	//identify the game from a telling file in the working directory
	if (gamenum == -1)
		gamenum = FS_IdentifyDefaultGameFromDir(newbase);
	//identify the game from a telling file relative to the exe's directory. for when shortcuts don't set the working dir sensibly.
	if (gamenum == -1 && host_parms.binarydir && *host_parms.binarydir && !fixedbase)
	{
		gamenum = FS_IdentifyDefaultGameFromDir(host_parms.binarydir);
		if (gamenum != -1)
			Q_strncpyz(newbase, host_parms.binarydir, sizeof_newbase);
	}
	if (gamenum == -1 && *com_homepath && com_homepathusable && !fixedbase)
	{
		gamenum = FS_IdentifyDefaultGameFromDir(com_homepath);
		if (gamenum != -1)
			Q_strncpyz(newbase, com_homepath, sizeof_newbase);
	}
	return gamenum;
}

static ftemanifest_t *FS_GenerateLegacyManifest(int game, const char *basedir)
{
	ftemanifest_t *man;
	const char *cexec;

	if (basedir)
	{	//see if the gamedir we're aiming for already has a default.fmf file...
		man = NULL;
		if (!man)
			man = FS_Manifest_ReadSystem(va("%s%s.fmf", basedir, gamemode_info[game].exename), basedir);
#ifdef BRANDING_NAME
		if (!man)
			man = FS_Manifest_ReadSystem(va("%s"STRINGIFY(BRANDING_NAME)".fmf", basedir), basedir);
#endif
		if (!man)
			man = FS_Manifest_ReadSystem(va("%sdefault.fmf", basedir), basedir);

		if (man)
		{
			if (!Q_strcasecmp(man->installation, gamemode_info[game].argname+1))
				return man;	//this seems to match what we were expecting. use its data instead of making one up.
			else
				FS_Manifest_Free(man);
		}
	}

	if (gamemode_info[game].manifestfile)
		man = FS_Manifest_ReadMem(NULL, basedir, gamemode_info[game].manifestfile);
	else
	{
		man = FS_Manifest_Create(NULL, basedir);

		Cmd_TokenizeString(va("game \"%s\"", gamemode_info[game].argname+1), false, false);
		FS_Manifest_ParseTokens(man);

		for (cexec = gamemode_info[game].customexec; cexec && cexec[0] == '/' && cexec[1] == '/'; )
		{
			char line[256];
			char *e = strchr(cexec, '\n');
			if (!e)
				break;
			Q_strncpyz(line, cexec+2, min(e-(cexec+2)+1, sizeof(line)));
			cexec = e+1;
			Cmd_TokenizeString(line, false, false);
			FS_Manifest_ParseTokens(man);
		}

		FS_Manifest_SetDefaultSettings(man, &gamemode_info[game]);
	}
	man->security = MANIFEST_SECURITY_INSTALLER;
	return man;
}

static void FS_AppendManifestGameArguments(ftemanifest_t *man)
{
	int i;

	if (!man)
		return;

	i = COM_CheckParm ("-basegame");
	if (i)
	{
		if (man->filename)
			Z_Free(man->filename);
		man->filename = NULL;
		do
		{
			Cmd_TokenizeString(va("basegame \"%s\"", com_argv[i+1]), false, false);
			FS_Manifest_ParseTokens(man);

			i = COM_CheckNextParm ("-basegame", i);
		}
		while (i && i < com_argc-1);
	}

	i = COM_CheckParm ("-game");
	if (i)
	{
		if (man->filename)
			Z_Free(man->filename);
		man->filename = NULL;
		do
		{
			Cmd_TokenizeString(va("gamedir \"%s\"", com_argv[i+1]), false, false);
			FS_Manifest_ParseTokens(man);

			i = COM_CheckNextParm ("-game", i);
		}
		while (i && i < com_argc-1);
	}

	i = COM_CheckParm ("+gamedir");
	if (i)
	{
		if (man->filename)
			Z_Free(man->filename);
		man->filename = NULL;
		do
		{
			Cmd_TokenizeString(va("gamedir \"%s\"", com_argv[i+1]), false, false);
			FS_Manifest_ParseTokens(man);

			i = COM_CheckNextParm ("+gamedir", i);
		}
		while (i && i < com_argc-1);
	}
}

#ifdef MANIFESTDOWNLOADS
static struct dl_download *curpackagedownload;
qboolean FS_DownloadingPackage(void)
{
	if (PM_IsApplying() & 3)
		return true;
	return !fs_manifest || !!curpackagedownload;
}

static void FS_ManifestUpdated(struct dl_download *dl)
{
	ftemanifest_t *man = fs_manifest;

	curpackagedownload = NULL;
	waitingformanifest--;

	if (dl->file)
	{
		if (dl->user_ctx == man)
		{
			size_t len = VFS_GETLEN(dl->file), len2;
			char *fdata = BZ_Malloc(len+1), *fdata2 = NULL;
			if (fdata)
			{
				VFS_READ(dl->file, fdata, len);
				fdata[len] = 0;
				man = FS_Manifest_ReadMem(fs_manifest->filename, fs_manifest->basedir, fdata);
				if (man)
				{
					//the updateurl MUST match the current one in order for the local version of the manifest to be saved (to avoid extra updates, and so it appears in the menu_mods)
					//this is a paranoia measure to avoid too much damage from buggy/malicious proxies that return empty pages or whatever.
					if (!man->updateurl || !fs_manifest->updateurl || strcmp(man->updateurl, fs_manifest->updateurl))
					{
						Con_Printf("Refusing to update manifest - updateurl changed from \"%s\" to \"%s\"\n", fs_manifest->updateurl, man->updateurl);
						FS_Manifest_Free(man);
					}
					else if (!man->basedir || !fs_manifest->basedir || strcmp(man->basedir, fs_manifest->basedir))	//basedir must match too... ie: not be overridden.
					{
						Con_Printf("Refusing to update manifest - basedir changed from \"%s\" to \"%s\"\n", fs_manifest->basedir, man->basedir);
						FS_Manifest_Free(man);
					}
					else if (!man->installation || !fs_manifest->installation || strcmp(man->installation, fs_manifest->installation))
					{
						Con_Printf("Refusing to update manifest - game changed from \"%s\" to \"%s\"\n", fs_manifest->installation, man->installation);
						FS_Manifest_Free(man);
					}
					else
					{
						man->blockupdate = true;	//don't download it multiple times. that's just crazy.
						if (man->filename)
						{
							vfsfile_t *f2 = FS_OpenVFS(fs_manifest->filename, "rb", FS_SYSTEM);
							if (f2)
							{
								len2 = VFS_GETLEN(f2);
								if (len != len2)
								{
									fdata2 = NULL;
									len2 = 0;
								}
								else
								{
									fdata2 = BZ_Malloc(len2);
									VFS_READ(f2, fdata2, len2);
								}
								VFS_CLOSE(f2);
								if (len == len2 && !memcmp(fdata, fdata2, len))
								{
									//files match, no need to use this new manifest at all.
									FS_Manifest_Free(man);
									man = NULL;
								}
								BZ_Free(fdata2);
							}
							if (man)
								FS_WriteFile(man->filename, fdata, len, FS_SYSTEM);
						}
						if (man)
							FS_ChangeGame(man, true, false);
					}
				}
				BZ_Free(fdata);
			}
		}

		VFS_CLOSE(dl->file);
		dl->file = NULL;
	}
	if (!waitingformanifest)
		PM_AddManifestPackages(man, true);
}
static void FS_BeginNextPackageDownload(ftemanifest_t *man)
{
	if (curpackagedownload || !man || com_installer)
		return;

	if (man == fs_manifest && man->updateurl && !man->blockupdate)
	{
		vfsfile_t *f = man->filename?FS_OpenVFS(man->filename, "ab", FS_SYSTEM):NULL;	//this is JUST to make sure its writable. don't bother updating it if it isn't.
		man->blockupdate = true;
		if (f)
		{
			VFS_CLOSE(f);

			Con_Printf("Updating manifest from %s\n", man->updateurl);
			waitingformanifest++;
			curpackagedownload = HTTP_CL_Get(man->updateurl, NULL, FS_ManifestUpdated);
			if (curpackagedownload)
			{
				curpackagedownload->user_ctx = man;
				return;
			}
		}
	}
}
void FS_BeginManifestUpdates(void)
{
	ftemanifest_t *man = fs_manifest;
	if (curpackagedownload || !man)
		return;

	if (!curpackagedownload)
		FS_BeginNextPackageDownload(man);
}
#else
qboolean FS_DownloadingPackage(void)
{
	return false;
}
void FS_BeginManifestUpdates(void)
{
}
#endif

static qboolean FS_FoundManifest(void *usr, ftemanifest_t *man, enum modsourcetype_e sourcetype)
{
	if (!*(ftemanifest_t**)usr)
		*(ftemanifest_t**)usr = man;
	else
		FS_Manifest_Free(man);
	return true;
}

//reads the default manifest based upon the basedir, the commandline arguments, the name of the exe, etc.
//may still fail if no game was identified.
//if fixedbasedir is true, stuff like -quake won't override/change the active basedir (ie: -basedir or gamedir switching without breaking gamedir)
static ftemanifest_t *FS_ReadDefaultManifest(char *newbasedir, size_t newbasedirsize, qboolean fixedbasedir)
{
	int i;
	int game = -1;
	ftemanifest_t *man = NULL;

	vfsfile_t *f;

	//commandline generally takes precedence
	if (!man && game == -1)
	{
		int i;
		for (i = 0; gamemode_info[i].argname; i++)
		{
			if (COM_CheckParm(gamemode_info[i].argname))
			{
				game = i;
				break;
			}
		}
	}

	//hopefully this will be used for TCs.
	if (!man && game == -1)
	{
		char exename[MAX_QPATH];
		COM_StripAllExtensions(COM_SkipPath(com_argv[0]), exename, sizeof(exename));
		//take away any amd64/x86/x86_64 postfix, so that people can have multiple cpu arch binaries sharing a single fmf
		if (strlen(exename) > strlen(ARCH_CPU_POSTFIX) && !strcmp(exename+strlen(exename)-strlen(ARCH_CPU_POSTFIX), ARCH_CPU_POSTFIX))
			exename[strlen(exename)-strlen(ARCH_CPU_POSTFIX)] = 0;
		//and then the trailing _ (before said postfix)
		if (exename[strlen(exename)] == '_')
			exename[strlen(exename)] = 0;
		//and hopefully we now have something consistent that we can try to use.

		if (!man)
			man = FS_Manifest_ReadSystem(va("%s%s.fmf", newbasedir, exename), newbasedir);
#ifdef BRANDING_NAME
		if (!man)
			man = FS_Manifest_ReadSystem(va("%s"STRINGIFY(BRANDING_NAME)".fmf", newbasedir), newbasedir);
#endif
		if (!man)
			man = FS_Manifest_ReadSystem(va("%sdefault.fmf", newbasedir), newbasedir);
		if (man)
			man->security = MANIFEST_SECURITY_DEFAULT;
	}

#if defined(ENGINE_HAS_ZIP) && defined(PACKAGE_PK3)
	if (!man && game == -1)
	{
		searchpathfuncs_t *pak;
		vfsfile_t *vfs;
		vfs = VFSOS_Open(com_argv[0], "rb");
		pak = FSZIP_LoadArchive(vfs, NULL, com_argv[0], com_argv[0], "");
		if (pak)
		{
			flocation_t loc;
			if (pak->FindFile(pak, &loc, "default.fmf", NULL))
			{
				f = pak->OpenVFS(pak, &loc, "rb");
				if (f)
				{
					size_t len = VFS_GETLEN(f);
					char *fdata = BZ_Malloc(len+1);
					if (fdata)
					{
						VFS_READ(f, fdata, len);
						fdata[len] = 0;
						man = FS_Manifest_ReadMem(NULL, NULL, fdata);
						if (man)
							man->security = MANIFEST_SECURITY_DEFAULT;
						BZ_Free(fdata);
					}
					VFS_CLOSE(f);
				}
			}
			pak->ClosePath(pak);
		}
	}
#endif


	//-basepack is primarily an android feature
	i = COM_CheckParm ("-basepack");
	while (!man && game == -1 && i && i < com_argc-1)
	{
		const char *pakname = com_argv[i+1];
		searchpathfuncs_t *pak;
		vfsfile_t *vfs = VFSOS_Open(pakname, "rb");
		pak = FS_OpenPackByExtension(vfs, NULL, pakname, pakname, "");
		if (pak)
		{
			flocation_t loc;
			if (pak->FindFile(pak, &loc, "default.fmf", NULL))
			{
				f = pak->OpenVFS(pak, &loc, "rb");
				if (f)
				{
					size_t len = VFS_GETLEN(f);
					char *fdata = BZ_Malloc(len+1);
					if (fdata)
					{
						VFS_READ(f, fdata, len);
						fdata[len] = 0;
						man = FS_Manifest_ReadMem(NULL, NULL, fdata);
						if (man)
							man->security = MANIFEST_SECURITY_DEFAULT;
						BZ_Free(fdata);
					}
					VFS_CLOSE(f);
				}
			}
			pak->ClosePath(pak);
		}
		i = COM_CheckNextParm ("-basepack", i);
	}


	if (!man && game == -1 && host_parms.manifest)
	{
		man = FS_Manifest_ReadMem(NULL, newbasedir, host_parms.manifest);
		if (man)
			man->security = MANIFEST_SECURITY_INSTALLER;
	}

	if (!man)
	{
		if (game == -1)
			game = FS_IdentifyDefaultGame(newbasedir, newbasedirsize, fixedbasedir);
		if (game != -1)
			man = FS_GenerateLegacyManifest(game, fixedbasedir?newbasedir:NULL);
	}

	FS_AppendManifestGameArguments(man);
	return man;
}

qboolean FS_FixPath(char *path, size_t pathsize)
{
	size_t len = strlen(path);
	if (len)
	{
		if (path[len-1] == '/')
			return true;
#ifdef _WIN32
		if (path[len-1] == '\\')
			return true;
#endif
		if (len >= pathsize-1)
			return false;
		path[len] = '/';
		path[len+1] = 0;
	}
	return true;
}

//this is potentially unsafe. needs lots of testing.
qboolean FS_ChangeGame(ftemanifest_t *man, qboolean allowreloadconfigs, qboolean allowbasedirchange)
{
	int i, j;
	char realpath[MAX_OSPATH-1];
	char newbasedir[MAX_OSPATH];
#ifdef PACKAGEMANAGER
	char *olddownloadsurl;
#endif
	qboolean fixedbasedir;
	qboolean reloadconfigs = false;
	qboolean builtingame = false;
	qboolean basedirchanged = false;
	flocation_t loc;
#ifdef MANIFESTDOWNLOADS
	qboolean allowdownload = man!=fs_manifest && allowreloadconfigs;	//or at least ask the user.
#endif

#ifdef HAVE_CLIENT
	qboolean allowvidrestart = true;
	char *vidfile[] = {"gfx.wad", "gfx/conback.lmp"/*q1*/,"gfx/menu/conback.lmp"/*h2*/,"pics/conback.pcx"/*q2*/,	//misc stuff
		"gfx/palette.lmp", "pics/colormap.pcx", "gfx/conchars.png"};		//palettes
	searchpathfuncs_t *vidpath[countof(vidfile)];
	char *menufile[] = {"menu.dat"/*mods*/, "gfx/ttl_main.lmp"/*q1*/, "pics/m_main_quit.pcx"/*q2*/, "gfx/menu/title0.lmp"/*h2*/};
	searchpathfuncs_t *menupath[countof(menufile)];
#endif

	//if any of these files change location, the configs will be re-execed.
	//note that we reuse path handles if they're still valid, so we can just check the pointer to see if it got unloaded/replaced.
	//quakers: cfg/* are listed too, since the boot exec prefers them (cl_main.c / sv_main.c).
	char *conffile[] = {"quake.rc", "hexen.rc", "default.cfg", "server.cfg", "cfg/default.cfg", "cfg/server.cfg"};
	searchpathfuncs_t *confpath[countof(conffile)];

#ifdef HAVE_CLIENT
	for (i = 0; i < countof(vidfile); i++)
	{
		if (allowvidrestart)
		{
			FS_FLocateFile(vidfile[i], FSLF_IFFOUND, &loc);	//q1
			vidpath[i] = loc.search?loc.search->handle:NULL;
		}
		else
			vidpath[i] = NULL;
	}
	for (i = 0; i < countof(menufile); i++)
	{
		if (allowreloadconfigs)
		{
			FS_FLocateFile(menufile[i], FSLF_IFFOUND|FSLF_SECUREONLY, &loc);
			menupath[i] = loc.search?loc.search->handle:NULL;
		}
		else
			menupath[i] = NULL;
	}
#endif

	if (allowreloadconfigs && fs_noreexec.ival)
		allowreloadconfigs = false;
	for (i = 0; i < countof(conffile); i++)
	{
		if (allowreloadconfigs)
		{
			FS_FLocateFile(conffile[i], FSLF_IFFOUND|FSLF_IGNOREPURE, &loc);	//q1
			confpath[i] = loc.search?loc.search->handle:NULL;
		}
		else
			confpath[i] = NULL;
	}

#if defined(FTE_TARGET_WEB) || defined(ANDROID) || defined(WINRT)
	//these targets are considered to be sandboxed already, and have their own app-based base directory which they will always use.
	Q_strncpyz (newbasedir, host_parms.basedir, sizeof(newbasedir));
	fixedbasedir = true;
#else
	i = COM_CheckParm ("-basedir");
	fixedbasedir = i && i < com_argc-1;
	Q_strncpyz (newbasedir, fixedbasedir?com_argv[i+1]:host_parms.basedir, sizeof(newbasedir));
#endif

	//make sure it has a trailing slash, or is empty. woo.
	FS_CleanDir(newbasedir, sizeof(newbasedir));

	if (!allowreloadconfigs || !allowbasedirchange || (man && fs_manifest && !Q_strcasecmp(man->installation, fs_manifest->installation)))
	{
		fixedbasedir = true;
		Q_strncpyz (newbasedir, com_gamepath, sizeof(newbasedir));
	}

	if (!man)
	{
		int found = 0;
		//if we're already running a game, don't autodetect.
		if (fs_manifest)
			return false;

		man = FS_ReadDefaultManifest(newbasedir, sizeof(newbasedir), fixedbasedir);

		if (!man)
		{
			found = FS_EnumerateKnownGames(FS_FoundManifest, &man, fixedbasedir);
			if (found != 1)
			{
				//we found more than 1 (or none)
				//if we're a client, display a menu to pick between them (or display an error)
				//servers can just use the first they find, they'd effectively just crash otherwise, but still give a warning.
				if (!isDedicated)
				{
					FS_Manifest_Free(man);
					man = NULL;
				}
				else if (found)
					Con_Printf(CON_WARNING "Warning: found multiple possible games. Using the first found (%s).\n", man->formalname);
				else
					Con_Printf(CON_ERROR "Error: unable to determine correct game/basedir.\n");
			}
		}
		if (!man)
		{
#ifdef _WIN32
			//quit straight out on windows. this prevents shitty sandboxed malware scanners from seeing bugs in opengl drivers and blaming us for it.
			if (!fixedbasedir && found == 0)
				Sys_Error("No recognised game data found in working directory:\n%s", com_gamepath);
#endif
			man = FS_Manifest_ReadMem(NULL, NULL,
				"FTEManifestVer 1\n"
				"game \"\"\n"
				"name \"" FULLENGINENAME "\"\n"
				"-set vid_fullscreen 0\n"
				"-set gl_font cour\n"
				"-set vid_width 640\n"
				"-set vid_height 480\n"
				);
		}
		if (!man)
			Sys_Error("couldn't generate dataless manifest\n");
	}

#ifdef PACKAGEMANAGER
	if (fs_manifest && fs_manifest->downloadsurl)
		olddownloadsurl = Z_StrDup(fs_manifest->downloadsurl);
	else if (!fs_manifest && man->downloadsurl)
		olddownloadsurl = Z_StrDup(man->downloadsurl);
	else
		olddownloadsurl = NULL;
#endif

	if (man->installation && *man->installation)
	{
		for (i = 0; gamemode_info[i].argname; i++)
		{
			if (!strcmp(man->installation, gamemode_info[i].argname+1))
			{
				//if there's no base dirs, edit the manifest to give it its default ones.
				for (j = 0; j < sizeof(man->gamepath) / sizeof(man->gamepath[0]); j++)
				{
					if (man->gamepath[j].path && (man->gamepath[j].flags&GAMEDIR_BASEGAME))
						break;
				}
				if (j == sizeof(man->gamepath) / sizeof(man->gamepath[0]))
				{
					for (j = 0; j < 4; j++)
						if (gamemode_info[i].dir[j])
						{
							Cmd_TokenizeString(va("basegame \"%s\"", gamemode_info[i].dir[j]), false, false);
							FS_Manifest_ParseTokens(man);
						}
				}

				if (!man->schemes)
				{
					Cmd_TokenizeString(va("schemes \"%s\"", gamemode_info[i].argname+1), false, false);
					FS_Manifest_ParseTokens(man);
				}

#ifdef PACKAGEMANAGER
				if (!man->downloadsurl && gamemode_info[i].downloadsurl)
				{
#ifndef FTE_TARGET_WEB
					if (*gamemode_info[i].downloadsurl == '/')
					{
						conchar_t musite[256], *e;
						char site[256];
						char *oldprefix = "http://fte.";
						char *newprefix = "https://updates.";
						e = COM_ParseFunString(CON_WHITEMASK, ENGINEWEBSITE, musite, sizeof(musite), false);
						COM_DeFunString(musite, e, site, sizeof(site)-1, true, true);
						if (!strncmp(site, oldprefix, strlen(oldprefix)))
						{
							memmove(site+strlen(newprefix), site+strlen(oldprefix), strlen(site)-strlen(oldprefix)+1);
							memcpy(site, newprefix, strlen(newprefix));
						}
						Cmd_TokenizeString(va("downloadsurl \"%s%s\"", site, gamemode_info[i].downloadsurl), false, false);
					}
					else
#endif
						Cmd_TokenizeString(va("downloadsurl \"%s\"", gamemode_info[i].downloadsurl), false, false);
					FS_Manifest_ParseTokens(man);
				}
				if (!man->installupd && gamemode_info[i].needpackages)
				{
					Cmd_TokenizeString(va("install \"%s\"", gamemode_info[i].needpackages), false, false);
					FS_Manifest_ParseTokens(man);
				}
#endif

				if (!man->protocolname)
				{
					Cmd_TokenizeString(va("protocolname \"%s\"", gamemode_info[i].protocolname), false, false);
					FS_Manifest_ParseTokens(man);
				}
				if (!man->defaultexec && gamemode_info[i].customexec)
				{
					const char *e = gamemode_info[i].customexec;
					while (e[0] == '/' && e[1] == '/')
					{
						e+=2;
						while(*e)
						{
							if (*e++ == '\n')
								break;
						}
					}
					man->defaultexec = Z_StrDup(e);
				}

				builtingame = true;
				if (!fixedbasedir)
				{
					if (man->basedir)
						Q_strncpyz (newbasedir, man->basedir, sizeof(newbasedir));
					else if (!FS_DirHasGame(newbasedir, i))
						if (Sys_FindGameData(man->formalname, man->installation, realpath, sizeof(realpath), man->security != MANIFEST_SECURITY_INSTALLER) && FS_FixPath(realpath, sizeof(realpath)) && FS_DirHasGame(realpath, i))
							Q_strncpyz (newbasedir, realpath, sizeof(newbasedir));
				}
				break;
			}
		}
	}

	if (!fixedbasedir)
	{
		if (!builtingame && !fixedbasedir && !FS_DirHasAPackage(newbasedir, man))
		{
			if (Sys_FindGameData(man->formalname, man->installation, realpath, sizeof(realpath), man->security != MANIFEST_SECURITY_INSTALLER) && FS_FixPath(realpath, sizeof(realpath)) && FS_DirHasAPackage(realpath, man))
				Q_strncpyz (newbasedir, realpath, sizeof(newbasedir));
			else if (man->basedir)
				Q_strncpyz (newbasedir, man->basedir, sizeof(newbasedir));
#if !defined(NOBUILTINMENUS) && defined(HAVE_CLIENT)
			else if (man != fs_manifest)
			{
#ifdef PACKAGEMANAGER
				Z_Free(olddownloadsurl);
#endif
				M_Menu_BasedirPrompt(man);
				return false;
			}
#endif
#ifdef HAVE_CLIENT
			else
			{	//no basedir known... switch to installer mode and ask the user where they want it (at least on windows)
				Z_Free(man->filename);
				man->filename = NULL;
				com_installer = true;
			}
#endif
		}
	}
	if (!fixedbasedir && !com_installer)
	{
		if (strcmp(com_gamepath, newbasedir))
		{
			Q_strncpyz (com_gamepath, newbasedir, sizeof(com_gamepath));
			basedirchanged = true;
		}
	}

	//now that we know what we're running and where we're running it, we can switch to it.
	if (man == fs_manifest)
	{
		//don't close anything. theoretically nothing is changing, and we don't want to load new defaults either.
	}
	else if (!fs_manifest || !strcmp(fs_manifest->installation?fs_manifest->installation:"", man->installation?man->installation:""))
	{
		if (!fs_manifest)
		{
			basedirchanged = true;
			reloadconfigs = true;
		}
		FS_Manifest_Free(fs_manifest);
	}
	else
	{
		FS_FreePaths();

		reloadconfigs = true;
	}
	fs_manifest = man;



#ifdef PACKAGEMANAGER
	if (basedirchanged)
		PM_ManifestChanged(man);

	if (man->security == MANIFEST_SECURITY_NOT && strcmp(man->downloadsurl?man->downloadsurl:"", olddownloadsurl?olddownloadsurl:""))
	{	//make sure we only fuck over the user if this is a 'secure' manifest, and not hacked in some way.
		Z_Free(man->downloadsurl);
		man->downloadsurl = olddownloadsurl;
	}
	else
		Z_Free(olddownloadsurl);
#else
	(void)basedirchanged;
#endif

	//make sure it has a trailing slash, or is empty. woo.
	FS_CleanDir(com_gamepath, sizeof(com_gamepath));

	//quakers: finish any update that was interrupted mid-apply. THIS is the one safe moment --
	//com_gamepath is final and cleaned, but on first boot nothing is mounted and no plugin is
	//loaded yet, so every destination is closeable. (The tail of COM_InitFilesystem, which is
	//where you would expect this, runs before com_gamepath is assigned at all.) QKU_ReplayJournal
	//runs once per process, so a mid-session gamedir change -- where packs ARE open -- skips it.
#ifndef MASTERONLY
	QKU_ReplayJournal();
#endif

	{
		qboolean oldhome = com_homepathenabled;
		COM_InitHomedir(man);

		if (com_homepathenabled != oldhome)
		{
			if (com_homepathenabled)
				Con_TPrintf("Using home directory \"%s\"\n", com_homepath);
			else
				Con_TPrintf("Disabled home directory support\n");
		}
	}

#ifdef ANDROID
	{
		//write a .nomedia file to avoid people from getting random explosion sounds etc interspersed with their music
		vfsfile_t *f;
		char nomedia[MAX_OSPATH];
		//figure out the path we're going to end up writing to
		if (com_homepathenabled)
			snprintf(nomedia, sizeof(nomedia), "%s%s", com_homepath, ".nomedia");
		else
			snprintf(nomedia, sizeof(nomedia), "%s%s", com_gamepath, ".nomedia");

		//make sure it exists.
		f = VFSOS_Open(nomedia, "rb");
		if (!f)	//don't truncate
		{
			COM_CreatePath(nomedia);
			f = VFSOS_Open(nomedia, "wb");
		}
		if (f)
			VFS_CLOSE(f);
	}
#endif

	//our basic filesystem should be okay, but no packages loaded yet.
#ifdef MANIFESTDOWNLOADS
	//make sure the package manager knows what its meant to know...
	PM_AddManifestPackages(man, allowdownload);
#endif

	if (Sys_LockMutex(fs_thread_mutex))
	{
#ifdef HAVE_CLIENT
		int vidrestart = FS_GameIsInitialised()?false:2;
#endif

		FS_ReloadPackFilesFlags(~0);

		Sys_UnlockMutex(fs_thread_mutex);

		FS_BeginManifestUpdates();

#ifdef MANIFESTDOWNLOADS
		if (FS_DownloadingPackage() && fs_loadedcommand)
			allowreloadconfigs = false;
#endif

		COM_CheckRegistered();

#ifdef HAVE_CLIENT
		if (qrenderer != QR_NONE && allowvidrestart && !vidrestart)
		{
			for (i = 0; i < countof(vidfile); i++)
			{
				FS_FLocateFile(vidfile[i], FSLF_IFFOUND, &loc);
				if (vidpath[i] != (loc.search?loc.search->handle:NULL))
				{
					vidrestart = true;
					Con_DPrintf("Restarting video because %s has changed\n", vidfile[i]);
				}
			}
		}
#endif

		if (allowreloadconfigs)
		{
			if (!reloadconfigs)
				for (i = 0; i < countof(conffile); i++)
				{
					FS_FLocateFile(conffile[i], FSLF_IFFOUND|FSLF_IGNOREPURE, &loc);
					if (confpath[i] != (loc.search?loc.search->handle:NULL))
					{
						reloadconfigs = true;
						Con_DPrintf("Reloading configs because %s has changed\n", conffile[i]);
						break;
					}
				}

			if (reloadconfigs)
			{
				Cvar_SetEngineDefault(&fs_gamename, man->formalname?man->formalname:"FTE");
				Cvar_SetEngineDefault(&com_protocolname, man->protocolname?man->protocolname:"FTE");
				//FIXME: flag this instead and do it after a delay?
				Cvar_ForceSet(&fs_gamename, fs_gamename.enginevalue);
				Cvar_ForceSet(&com_protocolname, com_protocolname.enginevalue);

#ifdef HAVE_SERVER
				if (isDedicated)
					SV_ExecInitialConfigs(man->defaultexec?man->defaultexec:"");
				else
#endif
#ifdef HAVE_CLIENT
				if (1)
				{
					CL_ExecInitialConfigs(man->defaultexec?man->defaultexec:"", vidrestart==2);
					vidrestart = false;
				}
				else
#endif
				{
					COM_ParsePlusSets(true);
					Cbuf_Execute ();
				}
			}
#ifdef HAVE_CLIENT

			if (Cmd_Exists("ui_restart"))	//if we're running a q3 ui, restart it now...
				Cbuf_InsertText("ui_restart\n", RESTRICT_LOCAL, false);
#endif

			if (fs_loadedcommand)
			{
				Cbuf_AddText(fs_loadedcommand, RESTRICT_INSECURE);
				Z_Free(fs_loadedcommand);
				fs_loadedcommand = NULL;
			}
		}
#ifdef HAVE_CLIENT
		if (vidrestart == 2)
		{	//done when we picked an initial mod to run (so managed to actually read user settings instead of being forced windowed)
			Cbuf_AddText ("vid_restart\n", RESTRICT_LOCAL);
			vidrestart = false;
		}
		else if (vidrestart)
		{
			Cbuf_AddText ("vid_reload\n", RESTRICT_LOCAL);
			vidrestart = false;
		}


		if (qrenderer != QR_NONE && allowreloadconfigs)
		{
			for (i = 0; i < countof(menufile); i++)
			{
				FS_FLocateFile(menufile[i], FSLF_IFFOUND, &loc);
				if (menupath[i] != (loc.search?loc.search->handle:NULL))
				{
					Cbuf_AddText ("menu_restart\n", RESTRICT_LOCAL);
					break;
				}
			}
		}
#endif

		//rebuild the cache now, should be safe to waste some cycles on it
		COM_FlushFSCache(false, true);
	}

#ifdef HAVE_CLIENT
	Validation_FlushFileList();	//prevent previous hacks from making a difference.
#endif

	{
		void (QDECL *callback)(struct cvar_s *var, char *oldvalue) = fs_game.callback;
		fs_game.callback = NULL;
		Cvar_ForceSet(&fs_game, FS_GetGamedir(false));
		fs_game.callback = callback;
	}
	Cvar_ForceSet(&fs_gamepath, va("%s%s", com_gamepath, FS_GetGamedir(false)));
	Cvar_ForceSet(&fs_basepath, com_gamepath);
	Cvar_ForceSet(&fs_homepath, com_gamepath);

	Mods_FlushModList();

	return true;
}

void FS_CreateBasedir(const char *path)
{
	vfsfile_t *f;
	com_installer = false;
	if (path)
	{
		Q_strncpyz (com_gamepath, path, sizeof(com_gamepath));
		COM_CreatePath(com_gamepath);
	}
	fs_manifest->security = MANIFEST_SECURITY_INSTALLER;
	FS_ChangeGame(fs_manifest, true, false);

	if (path && host_parms.manifest)
	{
		f = FS_OpenVFS("default.fmf", "wb", FS_ROOT);
		if (f)
		{
			VFS_WRITE(f, host_parms.manifest, strlen(host_parms.manifest));
			VFS_CLOSE(f);
		}
	}
}

typedef struct
{
	qboolean anygamedir;
	const char *basedir;
	int found;
	qboolean (*callback)(void *usr, ftemanifest_t *man, enum modsourcetype_e sourcetype);
	enum modsourcetype_e sourcetype;
	void *usr;
	int legacyid;
} fmfenums_t;
static int QDECL FS_EnumeratedFMF(const char *fname, qofs_t fsize, time_t mtime, void *inf, searchpathfuncs_t *spath)
{
	ftemanifest_t *man = NULL;
	fmfenums_t *e = inf;
	vfsfile_t *f = NULL;		
	if (spath)
	{
		flocation_t loc;
		if (spath->FindFile(spath, &loc, fname, NULL))
		{
			f = spath->OpenVFS(spath, &loc, "rb");
			if (f)
			{
				size_t l = VFS_GETLEN(f);
				char *data = Z_Malloc(l+1);
				if (data)
				{
					VFS_READ(f, data, l);
					data[l] = 0;	//just in case.

					man = FS_Manifest_ReadMem(NULL, e->basedir, data);
					Z_Free(data);
				}
				VFS_CLOSE(f);
			}
		}
	}
	else if (e->basedir == com_gamepath)
		man = FS_Manifest_ReadMod(fname);
	else
	{
		man = FS_Manifest_ReadSystem(fname, e->basedir);

		if (man && !man->basedir && man->installation && *man->installation)
		{	//try and give it a proper gamedir...
			char basedir[MAX_OSPATH];

			//enables sources etc.
			man->security = MANIFEST_SECURITY_INSTALLER;

			if (Sys_FindGameData(NULL, man->installation, basedir, sizeof(basedir), false))
				man->basedir = Z_StrDup(basedir);
		}
	}

	if (man)
	{
		if (!e->anygamedir && man->basedir && strcmp(man->basedir, com_gamepath))
			FS_Manifest_Free(man);
		else if (e->callback(e->usr, man, e->sourcetype))
			e->found++;
		else
			FS_Manifest_Free(man);
	}

	return true;
}

static void FS_EnumeratedBasedir(void *vctx, const char *foundbasedir)
{
	fmfenums_t *e = vctx;
	ftemanifest_t *man;
	man = FS_GenerateLegacyManifest(e->legacyid, foundbasedir);
	if (e->callback(e->usr, man, MST_INTRINSIC))
		e->found++;
	else
		FS_Manifest_Free(man);
}

//callback must call FS_Manifest_Free or return false.
int FS_EnumerateKnownGames(qboolean (*callback)(void *usr, ftemanifest_t *man, enum modsourcetype_e sourcetype), void *usr, qboolean fixedbasedir)
{
	int i;
	char basedir[MAX_OSPATH];
	fmfenums_t e;
	ftemanifest_t *man;
	e.anygamedir = (!fs_manifest || !*fs_manifest->installation) && !fixedbasedir;
	e.found = 0;
	e.callback = callback;
	e.usr = usr;

	if (e.anygamedir)
	{
		e.basedir = com_gamepath;
		man = FS_ReadDefaultManifest(com_gamepath, 0, true);
		if (man)
		{
			if (e.callback(e.usr, man, MST_DEFAULT))
				e.found++;
			else
				FS_Manifest_Free(man);
		}
	}

	//okay, no manifests in the basepack, try looking in the basedir.
	//this defaults to the working directory. perhaps try the exe's location instead?
	e.basedir = com_gamepath;
	e.sourcetype = MST_BASEDIR;
	Sys_EnumerateFiles(com_gamepath, "*.fmf", FS_EnumeratedFMF, &e, NULL);
	if (*com_homepath)
	{
		e.sourcetype = MST_HOMEDIR;
		Sys_EnumerateFiles(com_homepath, "*.fmf", FS_EnumeratedFMF, &e, NULL);
	}

//	if (e.anygamedir)
	{
#ifdef __unix__
		const char *dirs = getenv("XDG_CONFIG_DIRS");
		if (!dirs || !*dirs)
			dirs = "/etc/xdg";

		e.basedir = NULL;
		e.sourcetype = MST_SYSTEM;
		while (dirs && *dirs)
		{
			dirs = COM_ParseStringSetSep(dirs, ':', basedir, sizeof(basedir));
			if (*basedir)
				FS_CleanDir(basedir, sizeof(basedir));
			Q_strncatz(basedir, "fteqw/*.fmf", sizeof(basedir));
			Sys_EnumerateFiles(NULL, basedir, FS_EnumeratedFMF, &e, NULL);
		}
#endif
	}

	//-basepack is primarily an android feature, where the apk file is specified.
	//this allows custom mods purely by customising the apk
	e.basedir = host_parms.basedir;
	e.sourcetype = MST_SYSTEM;
	i = COM_CheckParm ("-basepack");
	while (i && i < com_argc-1)
	{
		const char *pakname = com_argv[i+1];
		searchpathfuncs_t *pak;
		vfsfile_t *vfs = VFSOS_Open(pakname, "rb");
		pak = FS_OpenPackByExtension(vfs, NULL, pakname, pakname, "");
		if (pak)
		{
			pak->EnumerateFiles(pak, "*.fmf", FS_EnumeratedFMF, &e);
			pak->ClosePath(pak);
		}
		i = COM_CheckNextParm ("-basepack", i);
	}

	//right, no fmf files anywhere.
	//just make stuff up from whatever games they may have installed on their system.
	for (i = 0; gamemode_info[i].argname; i++)
	{
		Q_strncpyz(basedir, com_gamepath, sizeof(basedir));
		if (gamemode_info[i].manifestfile ||
			((gamemode_info[i].exename || (i>0&&gamemode_info[i].customexec&&gamemode_info[i-1].customexec&&strcmp(gamemode_info[i].customexec,gamemode_info[i-1].customexec))) && FS_DirHasGame(basedir, i)))
		{
			man = FS_GenerateLegacyManifest(i, basedir);
			if (e.callback(e.usr, man, MST_INTRINSIC))
				e.found++;
			else
				FS_Manifest_Free(man);
		}
		else if (e.anygamedir)
		{
			e.legacyid = i;
			Sys_FindBaseDirs(NULL, gamemode_info[i].argname+1, FS_EnumeratedBasedir,&e);
		}
	}
	return e.found;
}

//attempts to find a new basedir for 'input', changing to it as appropriate
//returns fixed up filename relative to the new gamedir.
//input must be an absolute path.
qboolean FS_FixupGamedirForExternalFile(char *input, char *filename, size_t fnamelen)
{
	char syspath[MAX_OSPATH];
	char gamepath[MAX_OSPATH];
	void *iterator;
	char *sep,*bs;
	char *src = NULL;

	Q_strncpyz(filename, input, fnamelen);

	iterator = NULL;
	while(COM_IteratePaths(&iterator, syspath, sizeof(syspath), gamepath, sizeof(gamepath)))
	{
		if (!Q_strncasecmp(syspath, filename, strlen(syspath)))
		{
			src = filename+strlen(syspath);
			memmove(filename, src, strlen(src)+1);
			break;
		}
	}
	if (!src)
	{
		for(;;)
		{
			sep = strchr(filename, '\\');
			if (sep)
				*sep = '/';
			else
				break;
		}
		for (sep = NULL;;)
		{
			bs = sep;
			sep = strrchr(filename, '/');
			if (bs)
				*bs = '/';
			if (sep)
			{
				int game;
				*sep = 0;
				if (strchr(filename, '/'))	//make sure there's always at least one /
				{
					char temp[MAX_OSPATH];
					Q_snprintfz(temp, sizeof(temp), "%s/", filename);
					game = FS_IdentifyDefaultGameFromDir(temp);
					if (game != -1)
					{
						static char newbase[MAX_OSPATH];
						if (!host_parms.basedir || strcmp(host_parms.basedir, filename))
						{
							Con_Printf("switching basedir+game to %s for %s\n", filename, input);
							Q_strncpyz(newbase, filename, sizeof(newbase));
							host_parms.basedir = newbase;
							FS_ChangeGame(FS_GenerateLegacyManifest(game, newbase), true, true);
						}
						*sep = '/';
						sep = NULL;
						src = filename+strlen(host_parms.basedir);
						memmove(filename, src, strlen(src)+1);
						break;
					}
				}
			}
			else
				break;
		}
		if (sep)
			*sep = '/';
	}
	if (!src && host_parms.binarydir && !Q_strncasecmp(host_parms.binarydir, filename, strlen(host_parms.binarydir)))
	{
		src = filename+strlen(host_parms.binarydir);
		memmove(filename, src, strlen(src)+1);
	}
	if (!src && host_parms.basedir && !Q_strncasecmp(host_parms.basedir, filename, strlen(host_parms.basedir)))
	{
		src = filename+strlen(host_parms.basedir);
		memmove(filename, src, strlen(src)+1);
	}
	if (!src)
	{
		Q_snprintfz(filename, fnamelen, "#%s", input);
		return false;
	}
	if (*filename == '/' || *filename == '\\')
		memmove(filename, filename+1, strlen(filename+1)+1);

	sep = strchr(filename, '/');
	bs = strchr(filename, '\\');
	if (bs && (!sep || bs < sep))
		sep = bs;
	if (sep)
	{
		Con_Printf("switching gamedir for %s\n", filename);
		*sep = 0;
		COM_Gamedir(filename, NULL);
		memmove(filename, sep+1, strlen(sep+1)+1);
		return true;
	}
	Q_snprintfz(filename, fnamelen, "#%s", input);
	return false;
}

void Cvar_GamedirChange(void);
void		Plug_Shutdown(qboolean preliminary);

/*mod listing management*/
static struct modlist_s *modlist;
static size_t nummods;
static qboolean modsinited;
void Mods_FlushModList(void)
{
	while (nummods)
	{
		nummods--;
		if (modlist[nummods].manifest)
			FS_Manifest_Free(modlist[nummods].manifest);
		if (modlist[nummods].description)
			Z_Free(modlist[nummods].description);
		if (modlist[nummods].gamedir)
			Z_Free(modlist[nummods].gamedir);
	}
	if (modlist)
		Z_Free(modlist);
	modlist = NULL;
	modsinited = false;
}

static qboolean Mods_AddManifest(void *usr, ftemanifest_t *man, enum modsourcetype_e sourcetype)
{
	int p, best = -1;
	int i = nummods;

	switch(sourcetype)
	{
	case MST_SYSTEM:	//part of the app's install or via some other system package that should be found upfront.
	case MST_INTRINSIC:	//embedded into the engine (very little info)
		//if we seem to already know about this game in the same basedir then assume its a dupe. don't care
		//note that intrinsics are ignored entirely if someone took the time to make any other kind of fmf for that basedir.
		for (p = 0; p < nummods; p++)
		{
			if (	modlist[p].manifest &&
					!strcmp(modlist[p].manifest->basedir?modlist[p].manifest->basedir:"", man->basedir?man->basedir:"") &&
					!strcmp(modlist[p].manifest->mainconfig?modlist[p].manifest->mainconfig:"", man->mainconfig?man->mainconfig:"") &&
					((modlist[p].sourcetype!=MST_INTRINSIC&&sourcetype==MST_INTRINSIC) || !Q_strcasecmp(modlist[p].manifest->installation, man->installation)))
				return false;
		}
		break;
	case MST_DEFAULT:	//the default.fmf (basically MST_BASEDIR, but posh)
	case MST_BASEDIR:	//fmf found inside the basedir we're using  (yeah, weird, you'll have to pick the base game to switch basedir first).
	case MST_HOMEDIR:	//fmf found inside the homedir of the mod we're using (yeah, weird, you'll have to pick the base game first)
	case MST_GAMEDIR:	//found inside a gamedir...
	case MST_UNKNOWN:	//shouldn't really be hit.
		break;
	}

	for (p = 0; p < countof(man->gamepath); p++)
		if (man->gamepath[p].path)
		{
			if (man->gamepath[p].flags & (GAMEDIR_PRIVATE|GAMEDIR_STEAMGAME))
				continue;	//don't pick paths that don't make sense to others.
			if (!(man->gamepath[p].flags & GAMEDIR_BASEGAME) || (best<0||(man->gamepath[best].flags & GAMEDIR_BASEGAME)))
				best = p;
		}
	if (best < 0)
	{
		modlist = BZ_Realloc(modlist, (i+1) * sizeof(*modlist));
		modlist[i].manifest = man;
		modlist[i].sourcetype = sourcetype;
		modlist[i].gamedir = Z_StrDup("?");
		modlist[i].description = man->formalname?Z_StrDup(man->formalname):NULL;
		nummods = i+1;
		return true; //no gamedirs? wut? some partially-defined game we don't recognise?
	}

	modlist = BZ_Realloc(modlist, (i+1) * sizeof(*modlist));
	modlist[i].manifest = man;
	modlist[i].sourcetype = sourcetype;
	modlist[i].gamedir = Z_StrDup(man->gamepath[best].path);
	modlist[i].description = man->formalname?Z_StrDup(man->formalname):NULL;
	nummods = i+1;
	return true;
}
static int Mods_WasPackageOrDatFound(const char *fname, qofs_t ofs, time_t modtime, void *usr, searchpathfuncs_t *spath)
{	//we check for *.dat too, because we care about [qw]progs.dat/menu.dat/csprogs.dat or possibly addons. hopefully we can get away with such a generic extension.
	const char *ext = COM_GetFileExtension(fname, NULL);
	if (!Q_strcasecmp(ext, ".pk3") || !Q_strcasecmp(ext, ".pak") || !Q_strcasecmp(ext, ".dat"))
		return false;	//found one, can stop searching now
	//FIXME: pk3dir
	return true;	//keep looking for one
}
static int Mods_WasMapFound(const char *fname, qofs_t ofs, time_t modtime, void *usr, searchpathfuncs_t *spath)
{
	const char *ext = COM_GetFileExtension(fname, NULL);
	if (!Q_strcasecmp(ext, ".gz"))
		ext = COM_GetFileExtension(fname, ext);
	//don't bother looking for .map
	if (!Q_strcasecmp(ext, ".bsp"   ) || !Q_strcasecmp(ext, ".hmp"   ) ||
		!Q_strcasecmp(ext, ".bsp.gz") || !Q_strcasecmp(ext, ".hmp.gz"))
		return false;	//found one, can stop searching now
	return true;	//keep looking for one
}
static int QDECL Mods_AddGamedir(const char *fname, qofs_t fsize, time_t mtime, void *usr, searchpathfuncs_t *spath)
{
	char *desc;
	size_t l = strlen(fname);
	int i, p;
	char gamedir[MAX_QPATH];
	const char *basedir = usr;
	if (l && fname[l-1] == '/' && l < countof(gamedir) && !strchr(fname, '\\')/*SDL3 seems buggy on windows - wildcards are not meant to match to '/'.. but windows uses '\' so far too much nesting.*/)
	{
		l--;
		memcpy(gamedir, fname, l);
		gamedir[l] = 0;

		if (strchr(gamedir, ';') || !FS_GamedirIsOkay(gamedir, false))	//this is enumeration, so don't spam.
			return true;	//don't list it if we can't use it anyway.

		for (i = 0; i < nummods; i++)
		{
			//don't add dupes (can happen from basedir+homedir)
			//if the gamedir was already included in one of the manifests, don't bother including it again.
			//this generally removes id1.
			if (modlist[i].manifest)
			{
				for (p = 0; p < countof(fs_manifest->gamepath); p++)
					if (modlist[i].manifest->gamepath[p].path)
						if (!Q_strcasecmp(modlist[i].manifest->gamepath[p].path, gamedir))
							return true;
			}
			else if (modlist[i].gamedir)
			{
				if (!Q_strcasecmp(modlist[i].gamedir, gamedir))
					return true;
			}
		}

		if ((desc = FS_MallocFile(va("%s%s/modinfo.txt", basedir, gamedir), FS_SYSTEM, NULL)))
			;	//dp's modinfo.txt thing (which no mod seems to use anyway)
		else if ((desc = FS_MallocFile(va("%s%s/description.txt", basedir, gamedir), FS_SYSTEM, NULL)))
			;	//quake3's description stuff
		else if ((desc = FS_MallocFile(va("%s%s/liblist.gam", basedir, gamedir), FS_SYSTEM, NULL)))
		{	//halflifeisms? o.O mneh why not
			size_t u;
			Cmd_TokenizeString(desc, false, false);
			FS_FreeFile(desc);
			desc = NULL;
			for (u = 0; u < Cmd_Argc(); u+=2)
			{
				if (!Q_strcasecmp(Cmd_Argv(u), "game"))
					desc = Cmd_Argv(u+1);
			}
			if (desc)
				desc = Z_StrDup(desc);
		}
		//we don't really know what it is. probably some useless subdir. report it only if it looks like there's something actually interesting in there
		else if (!Sys_EnumerateFiles(va("%s%s/", basedir, gamedir), "*.*", Mods_WasPackageOrDatFound, NULL, NULL) ||
				!Sys_EnumerateFiles(va("%s%s/maps/", basedir, gamedir), "*.*", Mods_WasMapFound, NULL, NULL))
			;	//stopped early means we found a file.
		else
			return true;	//nothing interesting there... don't bother to list it

		modlist = BZ_Realloc(modlist, (i+1) * sizeof(*modlist));
		modlist[i].manifest = NULL;
		modlist[i].gamedir = Z_StrDup(gamedir);
		modlist[i].description = desc;
		nummods = i+1;
	}
	return true;
}

static int QDECL Mods_SortMod(const void *first, const void *second)
{
	const struct modlist_s *a = first;
	const struct modlist_s *b = second;
	int d = 0;
	if (a->manifest || b->manifest)
	{
		if (a->manifest && b->manifest)
		{
			if (!d)
				d = Q_strcasecmp(a->manifest->formalname, b->manifest->formalname);
			if (!d)
				d = Q_strcasecmp(a->manifest->basedir, b->manifest->basedir);
			if (!d)
				d = strcmp(a->gamedir, b->gamedir);
		}
		else
			d = a->manifest?1:-1;	//put manifest-based ones first.
	}
	if (!d)
		d = strcmp(a->gamedir, b->gamedir);
	return d;
}
struct modlist_s *Mods_GetMod(size_t diridx)
{
	if (!modsinited)
	{
		int mancount;
		modsinited = true;
		FS_EnumerateKnownGames(Mods_AddManifest, NULL, *fs_manifest->installation);
		mancount = nummods;
		if (*fs_manifest->installation)
		{
			if (com_homepathenabled)
				Sys_EnumerateFiles(com_homepath, "*", Mods_AddGamedir, com_homepath, NULL);
			Sys_EnumerateFiles(com_gamepath, "*", Mods_AddGamedir, com_gamepath, NULL);
		}
		qsort(modlist+mancount, nummods-mancount, sizeof(*modlist), Mods_SortMod);
	}
	if (diridx < nummods)
		return &modlist[diridx];
	return NULL;
}



#if defined(HAVE_CLIENT) && defined(WEBCLIENT)
typedef struct
{
	char *manifestname;	//manifest getting written
	char *url;			//url to get the manifest from.
	char *mantext;		//contents of downloaded manifest...
	int mansize;
	ftemanifest_t *man;
} modinstall_t;
static void FS_ModInstallConfirmed(void *vctx, promptbutton_t button)
{
	modinstall_t *ctx = vctx;
	if (button == PROMPT_YES)
	{
		vfsfile_t *out = FS_OpenVFS(ctx->manifestname, "wb", FS_SYSTEM);
		if (out)
		{
			VFS_WRITE(out, ctx->mantext, ctx->mansize);
			VFS_CLOSE(out);

			FS_ChangeGame(ctx->man, true, true);
			ctx->man = NULL;
		}
	}
	Z_Free(ctx->mantext);
	Z_Free(ctx->url);
	Z_Free(ctx->manifestname);
	FS_Manifest_Free(ctx->man);
	Z_Free(ctx);
}
static void FS_ModInstallGot(struct dl_download *dl)
{
	modinstall_t *ctx = dl->user_ctx;
	if (dl->file && dl->status == DL_FINISHED)
	{
		ctx->mansize = VFS_GETLEN(dl->file);
		ctx->mantext = Z_Malloc(ctx->mansize+1);
		VFS_READ(dl->file, ctx->mantext, ctx->mansize);
		ctx->mantext[ctx->mansize] = 0;

		ctx->man = FS_Manifest_ReadMem(ctx->manifestname, com_gamepath, ctx->mantext);
		if (ctx->man && !strcmp(ctx->man->basedir, com_gamepath))
		{
			//should probably show just the hostname for brevity.
			Menu_Prompt(FS_ModInstallConfirmed, ctx, va(localtext("Install %s from\n%s ?"), ctx->man->formalname, ctx->url), "Install", NULL, "Cancel", true);
			return;
		}
	}

	FS_ModInstallConfirmed(ctx, PROMPT_CANCEL);
}
static void FS_ModInstall(const char *dest, const char *url)
{
	struct dl_download *dl;
	char fmfpath[MAX_OSPATH];

	ftemanifest_t *man = NULL;

	//find out a writable path for the fmf.
	if (!FS_SystemPath(va("%s.fmf", dest), FS_ROOT, fmfpath, sizeof(fmfpath)))
		return;

	//read it in if it exists.
	man = FS_Manifest_ReadMod(dest);
	if (man)
	{
		FS_ChangeGame(man, cfg_reload_on_gamedir.ival, false);
		return;
	}

	dl = HTTP_CL_Get(url, NULL, FS_ModInstallGot);
	if (dl)
	{
		modinstall_t *m = Z_Malloc(sizeof(*m));
		m->manifestname = Z_StrDup(fmfpath);
		m->url = Z_StrDup(url);
		dl->user_ctx = m;
#ifdef MULTITHREAD
		DL_CreateThread(dl, NULL, NULL);
#endif
	}
}
#else
static void FS_ModInstall(const char *dest, const char *url)
{
}
#endif


//switches manifests
//no args: lists known games
//1 arg:
//	~/quake/				trailing slash switches basedir (using said basedir's default manifest)
//  quake3					loads hardcoded mod
//	~/foo.fmf				loads the specified manifest
//	http://foo/bar.fmf		loads the specified manifest. archaic. doesn't save the fmf anywhere (will download its pk3s)
//2 args:
//	foo http://foo/bar.fmf	downloads to $basedir/foo.fmf if it doesn't exist (prompts), and then always loads it (like 'gamedir', no prompt when it already exists).
static void FS_ChangeGame_f(void)
{
	unsigned int i;
	const char *arg = Cmd_Argv(1);
	char *end;
	struct modlist_s *mod;
	ftemanifest_t *man;

	//don't execute this if we're executing rcon commands, as this can change game directories and ruin logging.
	if (cmd_blockwait)
		return;

	//RELOCATED, not added: this test used to sit BELOW the two forms that RETURN, so
	//neither ever reached it and a server's stufftext could switch to any installed
	//mod by index, or drive FS_ModInstall -- which switches to an already-installed
	//mod with no prompt at all.  Strict, like FS_RefuseInsecure and Patch 481's fs_*
	//gates, and for the reason 481's own comment gives: a server's stufftext and a
	//csprogs/menu localcmd BOTH run at INSECURE and these macros cannot tell them
	//apart.  So QC loses fs_changegame too; typed or exec'd locally it is unchanged
	//(RESTRICT_LOCAL).  Do NOT narrow this with !Cmd_FromGamecode(): the levels are
	//ordered LOCAL 29 < INSECURE 30 < SERVER 31, so that reads as "block untrusted,
	//allow QC" and means "block QC, allow the server" -- measured, Patch 483.
	if (Cmd_IsInsecure())
	{
		Con_Printf("Blocking insecure command: %s %s\n", Cmd_Argv(0), Cmd_Args());
		return;
	}

	if ((i = strtol(arg, &end, 10)) && !*end)
	{	//for use by qc. loading mods by number...
		mod = Mods_GetMod(--i);
		if (mod)
		{
#ifdef HAVE_CLIENT
			CL_Disconnect(NULL);
#endif
#ifdef HAVE_SERVER
			if (sv.state)
				SV_UnspawnServer();
#endif
			if (mod->manifest)
			{
				man = FS_Manifest_Clone(mod->manifest);	//FS_ChangeGame takes ownership... don't crash if its cached.
				FS_ChangeGame(man, true, true);
			}
			else
				COM_Gamedir(mod->gamedir, NULL);
#ifdef HAVE_CLIENT
//			Cbuf_AddText("menu_restart\n", RESTRICT_LOCAL);
#endif
		}
		return;
	}
	else if (Cmd_Argc()==3)
	{	//allowed to bypass insecurity.
		//acts like gamedir, but prompts if you try anything else.
		FS_ModInstall(arg, Cmd_Argv(2));
		return;
	}
	//the Cmd_IsInsecure() branch that stood here is now unreachable: the same
	//test runs before the two early-return forms above.
	else if (!*arg)
	{
		Con_Printf("Valid games/mods are:\n");
		for (i = 0; (mod = Mods_GetMod(i)); i++)
		{
			man = mod->manifest;
			if (man)
				Con_Printf("\t^[Game %u\\type\\fs_changegame \"%u\"%s^]: %s (%s, %s, %s)\n", i+1, i+1, Cmd_LinkTag(NULL, NULL), mod->description?mod->description:man->formalname, man->installation, man->filename?man->filename:"<INTERNAL>", man->basedir?man->basedir:"not installed");	//FTESurf: a mod's own words stay out of the link
			else
				Con_Printf("\t^[%s\\type\\gamedir \"%s\"%s^]%s%s\n", mod->gamedir, mod->gamedir, Cmd_LinkTag(mod->gamedir, NULL), mod->description?": ":"", mod->description?mod->description:"");
		}
	}
	else
	{
		arg = Z_StrDup(arg);
#ifdef HAVE_SERVER
		if (sv.state)
			SV_UnspawnServer();
#endif
#ifdef HAVE_CLIENT
		CL_Disconnect (NULL);
#endif
#ifdef PLUGINS
		Plug_Shutdown(true);
#endif
		Cvar_GamedirChange();

		if (strrchr(arg, '/') && !strrchr(arg, '/')[1])
		{	//ends in slash. a new basedir.
			Q_strncpyz(com_gamepath, arg, sizeof(com_gamepath));
			host_parms.basedir = com_gamepath;
			FS_ChangeGame(FS_ReadDefaultManifest(NULL, 0, true), true, true);
		}
		else
		{
			for (i = 0; gamemode_info[i].argname; i++)
			{
				if (!Q_strcasecmp(gamemode_info[i].argname+1, arg))
				{
					Con_Printf("Switching to %s\n", gamemode_info[i].argname+1);
					FS_ChangeGame(FS_GenerateLegacyManifest(i, NULL), true, true);
					break;
				}
			}

			if (!gamemode_info[i].argname)
			{
#ifdef HAVE_CLIENT
				if (!Host_RunFile(arg, strlen(arg), NULL))
					Con_Printf("Game unknown\n");
#endif
			}
		}
		Z_Free((char*)arg);

#ifdef PLUGINS
		Plug_Initialise(true);
#endif
#if defined(HAVE_CLIENT) && defined(Q3CLIENT)
		if (q3)
			q3->ui.Start();
#endif
	}
}

//this function exists for use by the QI plugin and uses hacked up variations of the default manifest.
static void FS_ChangeMod_f(void)
{
	char cachename[512];
	struct gamepacks packagespaths[16];
	int i;
	int packages = 0;
	const char *arg = "?";
	qboolean okay = false;
	char *dir = NULL;

	if (Cmd_IsInsecure())
		return;

	Z_Free(fs_loadedcommand);
	fs_loadedcommand = NULL;

	memset(packagespaths, 0, sizeof(packagespaths));

	for (i = 1; ; )
	{
		if (i == Cmd_Argc())
		{
			okay = true;
			break;
		}
		arg = Cmd_Argv(i++);
		if (!strcmp(arg, "package"))
		{
			arg = Cmd_Argv(i++);
			if (packages == countof(packagespaths))	//must leave space for one, as a terminator.
				continue;
			if (FS_PathURLCache(arg, cachename, sizeof(cachename)))
			{
				packagespaths[packages].url = Z_StrDup(arg);
				packagespaths[packages].path = Z_StrDup(cachename);
				packages++;
			}
		}
		else if (!strcmp(arg, "hash"))
		{
			if (!packages)
				break;
			arg = Cmd_Argv(i++);
//			packagespaths[packages-1].hash = Z_StrDup(arg);
		}
		else if (!strcmp(arg, "prefix"))
		{
			if (!packages)
				break;
			arg = Cmd_Argv(i++);
			packagespaths[packages-1].subpath = Z_StrDup(arg);
		}
		else if (!strcmp(arg, "dir"))
		{
			arg = Cmd_Argv(i++);
			Z_StrDupPtr(&dir, arg);
		}
		else if (!strcmp(arg, "map"))
		{
			Z_Free(fs_loadedcommand);
			arg = va("map \"%s\"\n", Cmd_Argv(i++));
			fs_loadedcommand = Z_StrDup(arg);
		}
		else if (!strcmp(arg, "spmap"))
		{
			Z_Free(fs_loadedcommand);
			arg = va("deathmatch 0;coop 0;spmap \"%s\"\n", Cmd_Argv(i++));
			fs_loadedcommand = Z_StrDup(arg);
		}
		else if (!strcmp(arg, "restart"))
		{
			Z_Free(fs_loadedcommand);
			fs_loadedcommand = Z_StrDup("restart\n");
		}
		else
			break;
	}

	if (okay)
		COM_Gamedir(dir?dir:"", packagespaths);
	else
	{
		Con_Printf("unsupported args: %s\n", arg);
		Z_Free(fs_loadedcommand);
		fs_loadedcommand = NULL;
	}
	Z_Free(dir);

	for (i = 0; i < packages; i++)
	{
		Z_Free(packagespaths[i].url);
		Z_Free(packagespaths[i].path);
		Z_Free(packagespaths[i].subpath);
	}
}

static void FS_ShowManifest_f(void)
{
	if (Cmd_IsInsecure())
		return;

	if (fs_manifest)
		FS_Manifest_Print(fs_manifest);
	else
		Con_Printf("no manifest loaded...\n");
}

static int QDECL FS_ArbitraryFile_cb (const char *name, qofs_t flags, time_t mtime, void *parm, searchpathfuncs_t *spath)
{
	struct xcommandargcompletioncb_s *ctx = parm;
	ctx->cb(name, NULL, NULL, ctx);
	return true;
}
void FS_ArbitraryFile_c(int argn, const char *partial, struct xcommandargcompletioncb_s *ctx)
{
	if (argn == 1)
	{
		COM_EnumerateFiles(va("%s*", partial), FS_ArbitraryFile_cb, ctx);
	}
}

//FIXME: this should come from the manifest, as fte_GAME or something
#ifdef _WIN32
	//windows gets formal names...
	#ifdef GAME_FULLNAME
		#define HOMESUBDIR GAME_FULLNAME
	#else
		#define HOMESUBDIR FULLENGINENAME
	#endif
#else
	//unix gets short names...
	#ifdef GAME_SHORTNAME
		#define HOMESUBDIR GAME_SHORTNAME
	#else
		#define HOMESUBDIR "fte"
	#endif
#endif

#if defined(_WIN32) && !defined(FTE_SDL) && !defined(WINRT) && !defined(_XBOX)
//so this is kinda screwy
//"CSIDL_LOCAL_APPDATA/FTE Quake" is what we switched to, but we only use it if the other home dirs don't exist
//"CSIDL_PERSONAL(My Documents)/My Games/FTE Quake" is what we used to use... but personal now somehow means upload-to-internet in a nicely insecure we-own-all-your-data kind of way...
//"%USERPROFILE%/My Documents/My Games/FTE Quake" is an attempt to fall back to the earlier lame path if everything else fails
//"%USERPROFILE%/Saved Games/FTE Quake" is what we probably should be using. I don't know who comes up with these random paths. We have updates+downloads+etc as well as just saves, so we prioritise localdata instead (stuff that you do NOT want microsoft to upload to the internet all the time).
#include <shlobj.h>
static qboolean FS_GetBestHomeDir(ftemanifest_t *manifest)
{	//win32 sucks.
	qboolean usehome = false;
	HRESULT (WINAPI *dSHGetFolderPathW) (HWND hwndOwner, int nFolder, HANDLE hToken, DWORD dwFlags, wchar_t *pszPath) = NULL;
	HRESULT (WINAPI *dSHGetKnownFolderPath) (const GUID *const rfid, DWORD dwFlags, HANDLE hToken, PWSTR *ppszPath) = NULL;
	dllfunction_t funcs[] =
	{
		{(void**)&dSHGetFolderPathW, "SHGetFolderPathW"},
		{NULL,NULL}
	};
	dllfunction_t funcsvista[] =
	{
		{(void**)&dSHGetKnownFolderPath, "SHGetKnownFolderPath"},
		{NULL,NULL}
	};
	DWORD winver = (DWORD)LOBYTE(LOWORD(GetVersion()));

	enum
	{
		WINHOME_LOCALDATA,
		WINHOME_SAVEDGAMES,
		WINHOME_DOCUMENTS,
		WINHOME_COUNT
	};

	struct
	{
		char path[MAX_OSPATH];
	} homedir[WINHOME_COUNT];
	int i;

	/*HMODULE shfolder =*/ Sys_LoadLibrary("shfolder.dll", funcs);
	/*HMODULE shfolder =*/ Sys_LoadLibrary("shell32.dll", funcsvista);

	if (dSHGetKnownFolderPath)
	{
		wchar_t *wide;
		static const GUID qFOLDERID_SavedGames = {0x4c5c32ff, 0xbb9d, 0x43b0, {0xb5, 0xb4, 0x2d, 0x72, 0xe5, 0x4e, 0xaa, 0xa4}};
		#define qKF_FLAG_CREATE 0x00008000
		if (SUCCEEDED(dSHGetKnownFolderPath(&qFOLDERID_SavedGames, qKF_FLAG_CREATE, NULL, &wide)))
		{
			narrowen(homedir[WINHOME_SAVEDGAMES].path, sizeof(homedir[WINHOME_SAVEDGAMES].path), wide);
			CoTaskMemFree(wide);
		}
	}

	if (dSHGetFolderPathW)
	{
		wchar_t wfolder[MAX_PATH];
		if (dSHGetFolderPathW(NULL, 0x5/*CSIDL_PERSONAL*/, NULL, 0, wfolder) == S_OK)
		{
			narrowen(homedir[WINHOME_DOCUMENTS].path, sizeof(homedir[WINHOME_DOCUMENTS].path), wfolder);
			Q_strncatz(homedir[WINHOME_DOCUMENTS].path, "/My Games", sizeof(homedir[WINHOME_DOCUMENTS].path));
		}
		//at some point, microsoft (in their infinitesimal wisdom) decided that 'CSIDL_PERSONAL' should mean 'CSIDL_GIVEITALLTOMICROSOFT'
		//so use the old/CSIDL_NOTACTUALLYPERSONAL path by default for compat, but if there's nothing there then switch to CSIDL_LOCAL_APPDATA instead
		if (dSHGetFolderPathW(NULL, 0x1c/*CSIDL_LOCAL_APPDATA*/, NULL, 0, wfolder) == S_OK)
		{
			narrowen(homedir[WINHOME_LOCALDATA].path, sizeof(homedir[WINHOME_LOCALDATA].path), wfolder);
		}
	}
	if (!*homedir[WINHOME_DOCUMENTS].path)
	{	//guess. sucks for non-english people.
		char *ev = getenv("USERPROFILE");
		if (ev)
			Q_snprintfz(homedir[WINHOME_DOCUMENTS].path, sizeof(homedir[WINHOME_DOCUMENTS].path), "%s/My Documents/My Games/%s/", ev, HOMESUBDIR);
	}
//	if (shfolder)
//		FreeLibrary(shfolder);


	for(i = 0; i < countof(homedir); i++)
	{
		char formal[MAX_OSPATH];
		char informal[MAX_OSPATH];
		if (!*homedir[i].path)
			continue; //erk, don't know, not valid/known on this system.
		if (!manifest || !manifest->formalname || (/*legacy compat hack case*/ !strcmp(manifest->formalname, "Quake") && strstr(HOMESUBDIR, "Quake")))
		{
			Q_snprintfz(formal, sizeof(formal), "%s/%s/", homedir[i].path, HOMESUBDIR); //'FTE Quake' or something hardcoded.
			*informal = 0;
		}
		else
		{
			if (		strchr(manifest->formalname, '(') ||	//ugly
						strchr(manifest->formalname, '[') ||	//ugly
						strchr(manifest->formalname, '.') ||	//ugly
						strchr(manifest->formalname, '\"') ||	//ugly (and invalid)
						strchr(manifest->formalname, '|') ||	//invalid
						strchr(manifest->formalname, '<') ||	//invalid
						strchr(manifest->formalname, '>') ||	//invalid
						strchr(manifest->formalname, '\\') ||	//long paths
						strchr(manifest->formalname, '/') ||	//long paths
						strchr(manifest->formalname, ':') ||	//alternative data stream separator
						strchr(manifest->formalname, '*') ||	//wildcard
						strchr(manifest->formalname, '?'))		//wildcard
				*formal = 0;	//don't use filenames with awkward chars...
			else
				Q_snprintfz(formal, sizeof(formal), "%s/%s/", homedir[i].path, manifest->formalname);		//'Quake' / 'The Wastes' / etc
			Q_snprintfz(informal, sizeof(informal), "%s/%s/", homedir[i].path, manifest->installation);	//'quake' / 'wastes' / etc
		}
		if (*formal && GetFileAttributesU(formal)!=INVALID_FILE_ATTRIBUTES) //path exists, use it.
		{
			Q_strncpyz(com_homepath, formal, sizeof(com_homepath));
			break;
		}
		else if (*informal && GetFileAttributesU(informal)!=INVALID_FILE_ATTRIBUTES) //path exists, use it.
		{
			Q_strncpyz(com_homepath, informal, sizeof(com_homepath));
			break;
		}
		else if (!*com_homepath)
		{
			if (!*informal)
				Q_strncpyz(com_homepath, formal, sizeof(com_homepath));
			else
				Q_strncpyz(com_homepath, informal, sizeof(com_homepath));
			continue;	//keep looking, we might still find one that actually exists.
		}
	}

	/*would it not be better to just check to see if we have write permission to the basedir?*/
	if (winver >= 0x6) // Windows Vista and above
		usehome = true; // always use home directory by default, as Vista+ mimics this behavior anyway
	else if (winver >= 0x5) // Windows 2000/XP/2003
		usehome = true;	//might as well follow this logic. We use .manifest stuff to avoid getting redirected to obscure locations, so access rights is all that is relevant, not whether we're an admin or not.

	if (usehome && manifest)
	{
		DWORD homeattr = GetFileAttributesU(com_homepath);
		DWORD baseattr = GetFileAttributesU(com_gamepath);
		if (homeattr != INVALID_FILE_ATTRIBUTES && (homeattr & FILE_ATTRIBUTE_DIRECTORY))
			return true; //okay something else already created it. continue using it.
		if (baseattr != INVALID_FILE_ATTRIBUTES && (baseattr & FILE_ATTRIBUTE_DIRECTORY))
		{	//windows has an _access function, but it doesn't actually bother to check if you're allowed to access it, so its utterly pointless.
			//instead try to append nothing to some file that'll probably exist anyway.
			//this MAY fail if another program has it open. windows sucks.
			//nettest: was VFSOS_Open("conhistory.txt","a") -- but conhistory now lives in the gamedir (console.c),
			//so probing it here just left a stray 0-byte conhistory.txt in the install root every launch.  Probe a
			//throwaway file and delete it instead, so the root stays clean.
			vfsfile_t *writetest = VFSOS_Open(".fte_writeprobe", "wb");
			if (!writetest)
				return true; //basedir isn't writable, we'll need our home! use it by default.
			VFS_CLOSE(writetest);
			Sys_remove(".fte_writeprobe");
		}
		//else don't use it (unless -usehome, anyway)
	}

	return false;
}
#elif defined(NOSTDIO)
static qboolean FS_GetBestHomeDir(ftemanifest_t *man)
{	//no studio? webgl port? no file system access = no homedirs!
	return false;
}
#else
#include <sys/stat.h>
static qboolean FS_GetBestHomeDir(ftemanifest_t *man)
{
	qboolean usehome = false;

	//on unix, we use environment settings.
	//if $HOME/.fte/ exists then we use that because of legacy reasons.
	//but if it doesn't exist then we use $XDG_DATA_HOME/.fte instead
	//we used to use $HOME/.#HOMESUBDIR/ but this is now only used if it actually exists AND the new path doesn't.
	//new installs use $XDG_DATA_HOME/#HOMESUBDIR/ instead
	char *ev = getenv("FTEHOME");
	if (ev && *ev)
	{
		if (ev[strlen(ev)-1] == '/')
			Q_strncpyz(com_homepath, ev, sizeof(com_homepath));
		else
			Q_snprintfz(com_homepath, sizeof(com_homepath), "%s/", ev);
		usehome = true; // always use home on unix unless told not to
		ev = NULL;
	}
	else
		ev = getenv("HOME");
	if (ev && *ev)
	{
		const char *xdghome;
		char oldhome[MAX_OSPATH];
		char newhome[MAX_OSPATH];
		struct stat s;
		char *installation	= (man && man->installation && *man->installation)?man->installation:HOMESUBDIR;
		usehome				= (man && man->installation && *man->installation)?true:false; //use it if we're running a game, otherwise don't bother if we're still loading.

		xdghome = getenv("XDG_DATA_HOME");
		if (!xdghome || !*xdghome)
			xdghome = va("%s/.local/share", ev);
		if (xdghome[strlen(xdghome)-1] == '/')
			Q_snprintfz(newhome, sizeof(newhome), "%s%s/", xdghome, installation);
		else
			Q_snprintfz(newhome, sizeof(newhome), "%s/%s/", xdghome, installation);

		if (ev[strlen(ev)-1] == '/')
			Q_snprintfz(oldhome, sizeof(oldhome), "%s.%s/", ev, installation);
		else
			Q_snprintfz(oldhome, sizeof(oldhome), "%s/.%s/", ev, installation);

		if (stat(newhome, &s) == -1 && stat(oldhome, &s) != -1)
			Q_strncpyz(com_homepath, oldhome, sizeof(com_homepath));
		else
			Q_strncpyz(com_homepath, newhome, sizeof(com_homepath));
	}

	if (usehome && man)
	{
		struct stat statbuf;
		if (stat(com_homepath, &statbuf) >= 0 && (statbuf.st_mode & S_IFMT)==S_IFDIR)
			return true; //okay something else already created it. continue using it.
		if (access(com_gamepath, W_OK) < 0)
			return true; //baesdir isn't writable, we'll need our home! use it by default.
		//else don't use it (unless -usehome, anyway)
	}
	return false;
}
#endif
static void COM_InitHomedir(ftemanifest_t *man)
{
	int i;

	//assume the home directory is the working directory.
	*com_homepath = '\0';

	if (man && (strstr(man->installation, "..") || strchr(man->installation, '/') || strchr(man->installation, '\\')))
		com_homepathusable = false; //don't even try to generate a relative homedir.
	else
		com_homepathusable = FS_GetBestHomeDir(man);
	com_homepathenabled = false;

	if (man && man->homedirtype == MANIFEST_NOHOMEDIR)
		com_homepathusable = false;
	else if (man && man->homedirtype == MANIFEST_FORCEHOMEDIR)
		com_homepathusable = true;

	i = COM_CheckParm("-homedir");
	if (i && i+1<com_argc)
	{	//explicitly override the homedir.
		Q_strncpyz(com_homepath, com_argv[i+1], sizeof(com_homepath));
		if (*com_homepath && com_homepath[strlen(com_homepath)-1] != '/')
			Q_strncatz(com_homepath, "/", sizeof(com_homepath));
		com_homepathusable = true;
	}
	if (COM_CheckParm("-usehome"))
		com_homepathusable = true;
	if (COM_CheckParm("-nohome"))
		com_homepathusable = false;
	if (!*com_homepath)
		com_homepathusable = false;

	com_homepathenabled = com_homepathusable;
}

#if defined(HAVE_DBUS) && !defined(HAVE_CLIENT)
#undef HAVE_DBUS
#endif
#ifdef HAVE_DBUS
void FS_OpenFilePicker_f(void);
#endif

/*
================
COM_InitFilesystem

note: does not actually load any packs, just makes sure the basedir+cvars+etc is set up. vfs_fopens will still fail.
================
*/
//=================================================================
//nettest (ENGINE_PATCHES.md P8): fs_load — on-demand low-priority game mounting
//=================================================================
// `fs_load <steam:Game/dir | C:\abs\path | reldir>` mounts an external game's
// directory at the LOWEST search priority: its assets/maps fill gaps, but the
// mod's own files ALWAYS win (no console-image / config / video override).  It
// loads the dir's sub-packages (.wad/.vpk/.iwd/.pk3/.pak).  The set is saved to
// <gamedir>/fs_addons.txt and auto-remounted on every searchpath rebuild, so it
// persists across launches.  Replaces always-mounted `basegame steam:...` lines
// (which mount at HIGH priority and hijack the mod's conback + video mode).
#define FS_ADDONS_FILE "fs_addons.txt"
//ftesurf (P276): "not found/installed" on its own sends a player looking for a
//game they can plainly see installed, on a drive the engine never looked at.  Say
//where to go next -- ONCE PER PASS, from the caller that knows a pass happened.
//(It lived inside FS_Addon_ResolveEx behind a said-once flag first.  That never
//printed: the filesystem is built more than once during boot, and the flag was
//spent on a pass whose console output nobody sees.  Counting failures in the loop
//is both simpler and provably in the same console state as the warnings.)
static void FS_SteamHint(void)
{
	Con_Printf("^7run ^2fs_steamlibs^7 to see where it looked, and\n"
			   "^2fs_steamlibs add ^7<path> to point it at another drive or folder.\n");
}

//`quiet` suppresses the not-installed warning for SPECULATIVE resolves - specs the engine
//invents rather than ones the user asked for.  FS_Addon_MountHD probes "<spec>_hd" for every
//line in fs_addons.txt, and an absent HD pack is the NORMAL case (of the games mounted here
//only a handful ship one), so warning about it produced a screenful of "not found/installed"
//at every boot for games that were never listed and are not missing.  An explicit `fs_load` /
//fs_addons.txt line still warns: there the spec came from the user and a typo is worth saying.
#define FS_QUAKE_PLAYER "quake-player"
static qboolean FS_Addon_ResolveEx(const char *arg, char *syspath, size_t syssize, qboolean quiet)
{
	if (!strcmp(arg, FS_QUAKE_PLAYER))
	{
		char dir[MAX_OSPATH];
		if (Sys_SteamHasFile(dir, sizeof(dir), "Quake/rerelease/id1", "pak0.pak"))
			return Q_snprintfz(syspath, syssize, "%s/pak0.pak", dir) < syssize;
		if (!quiet)
			Con_Printf(CON_WARNING"fs_load: Steam Quake remaster pak0.pak not found\n");
		return false;
	}
	if (!strncmp(arg, "steam:", 6))
	{	//"steam:Game/subdir" -> absolute path via the Steam registry (reuses the basegame resolver)
		char steamsub[MAX_OSPATH];
		const char *sl;
		Q_strncpyz(steamsub, arg+6, sizeof(steamsub));
		sl = strchr(steamsub, '/');
		if (!sl || !sl[1])
		{
			if (!quiet)
				Con_Printf(CON_WARNING"fs_load: malformed \"%s\" (expected steam:Game/dir)\n", arg);
			return false;
		}
		if (!Sys_SteamHasFile(syspath, syssize, steamsub, ""))
		{
			if (!quiet)
				Con_Printf(CON_WARNING"fs_load: steam game \"%s\" not found/installed\n", arg+6);
			return false;
		}
		return true;
	}
	if ((arg[0] && arg[1] == ':') || arg[0] == '/' || arg[0] == '\\')
		Q_strncpyz(syspath, arg, syssize);					//absolute path
	else
		Q_snprintfz(syspath, syssize, "%s/%s", com_gamepath, arg);	//relative to the install dir
	return true;
}
static qboolean FS_Addon_Resolve(const char *arg, char *syspath, size_t syssize)
{
	return FS_Addon_ResolveEx(arg, syspath, syssize, false);
}

//nettest (P26 Part 2): set/clear the worldmodel-load prefer-hint.  FS_SetPreferHint resolves a game SPEC
//(the same "steam:Game/dir" | abs | rel form fs_useaddons takes) to its absolute dir via the SAME resolver
//that produced each addon searchpath's logicalpath, so the substring match in FS_FLocateFile is exact and
//unambiguous (no "Call of Duty" vs "Call of Duty 2" prefix collision).  SV_SpawnServer sets it immediately
//before loading the map BSP and clears it immediately after, so ONLY that .bsp locate is biased.
void FS_SetPreferHint(const char *spec)
{
	char syspath[MAX_OSPATH];
	if (spec && *spec && FS_Addon_Resolve(spec, syspath, sizeof(syspath)))
		Q_strncpyz(fs_preferhint, syspath, sizeof(fs_preferhint));
	else
		fs_preferhint[0] = 0;
}
void FS_ClearPreferHint(void)
{
	fs_preferhint[0] = 0;
}

#define FS_MOMENTUM_BASE_SPEC "steam:Momentum Mod Playtest/mount"

//Mount only the named VPK, privately below the configured games, without rewriting
//their saved list. Mounting Momentum's whole mount/ dir would also load placeholders.
static qboolean FS_Addon_MountSourcePack(const char *spec, const char *syspath, const char *pakname)
{
	char pakpath[MAX_OSPATH];
	searchpath_t *s, *oldpaths = NULL;
	searchpathfuncs_t *parent, *pak;
	vfsfile_t *file;
	int i;

	for (i = 0; i < countof(searchpathformats); i++)
		if (searchpathformats[i].OpenNew && searchpathformats[i].extension &&
			!Q_strcasecmp(searchpathformats[i].extension, "vpk"))
			break;
	if (i == countof(searchpathformats))
		return false;	//plugin registration triggers a searchpath rebuild later

	Q_snprintfz(pakpath, sizeof(pakpath), "%s/%s", syspath, pakname);
	for (s = com_searchpaths; s; s = s->next)
		if (!Q_strcasecmp(s->logicalpath, pakpath))
			return true;
	file = VFSOS_Open(pakpath, "rb");
	if (!file)
		return false;
	parent = VFSOS_OpenPath(NULL, NULL, syspath, syspath, "");
	if (!parent)
	{
		VFS_CLOSE(file);
		return false;
	}
	//The VPK loader opens its numbered fragments through this temporary parent.
	pak = FS_OpenPackByExtension(file, parent, pakname, pakpath, "");
	parent->ClosePath(parent);
	if (!pak)
		return false;
	FS_AddPathHandleOrigin(&oldpaths, va("%s/%s", spec, pakname), pakpath, pak, "",
		SPF_ADDON|SPF_COPYPROTECTED|SPF_PRIVATE, 0, FSORIGIN_OSFILE, 0, 0, pakpath, syspath);
	Con_DPrintf("fs_load: automatic Source pack \"%s\"\n", pakpath);
	return true;
}
//FTESurf Patch 1656: a GoldSrc package may hold only what tools/gsrcpack.py writes: maps/<id>.bsp, WADs at its
//root, and models, sprites, sounds and sky images (P2231: and detail textures with the map's detail list). Anything else (a cfg, shader, progs, particle script) refuses
//the whole package, so a packing mistake cannot add a file the engine would run.
typedef struct {const char *bsp; int bad; char first[MAX_QPATH];} gspackcheck_t;
static int QDECL FS_Addon_PackFileOk(const char *fname, qofs_t fsize, time_t mtime, void *parm, searchpathfuncs_t *spath)
{
	gspackcheck_t *c = parm;
	const char *ext = COM_GetFileExtension(fname, NULL);
	size_t len = strlen(fname);
	qboolean ok;
	if (strchr(fname, '\\') || len >= MAX_QPATH)
		ok = false;
	else if (len && fname[len-1] == '/')
		ok = true;	//a directory entry
	else if (!Q_strcasecmp(fname, c->bsp))
		ok = true;
	else if (!Q_strcasecmp(ext, ".wad"))
		ok = !strchr(fname, '/');
	else if (!Q_strncasecmp(fname, "models/", 7))
		ok = !Q_strcasecmp(ext, ".mdl");
	else if (!Q_strncasecmp(fname, "sprites/", 8))
		ok = !Q_strcasecmp(ext, ".spr");
	else if (!Q_strncasecmp(fname, "sound/", 6) || !Q_strncasecmp(fname, "media/", 6))
		ok = !Q_strcasecmp(ext, ".wav") || !Q_strcasecmp(ext, ".mp3") || !Q_strcasecmp(ext, ".ogg");
	else if (!Q_strncasecmp(fname, "gfx/env/", 8))
		ok = !Q_strcasecmp(ext, ".tga") || !Q_strcasecmp(ext, ".bmp");
	else if (!Q_strncasecmp(fname, "gfx/detail/", 11))
		ok = !Q_strcasecmp(ext, ".tga");	//FTESurf Patch 2231: detail textures
	else if (!Q_strcasecmp(ext, ".txt"))
	{	//FTESurf Patch 2231: the map's own detail list, maps/<id>_detail.txt, and nothing else
		char want[MAX_QPATH];
		COM_StripExtension(c->bsp, want, sizeof(want));
		Q_strncatz(want, "_detail.txt", sizeof(want));
		ok = !Q_strcasecmp(fname, want);
	}
	else
		ok = false;
	if (!ok && !c->bad++)
		Q_strncpyz(c->first, fname, sizeof(c->first));
	return true;
}
//One archive as an addon mount (a GoldSrc map package). UNTRUSTED: third-party files, so nothing in it answers a
//secure lookup or a ruleset read.
static qboolean FS_Addon_MountPack(const char *arg, const char *syspath)
{
	char dir[MAX_OSPATH], bsp[MAX_QPATH], id[MAX_QPATH];
	searchpath_t *s, *oldpaths = NULL;
	searchpathfuncs_t *pak;
	vfsfile_t *file;
	gspackcheck_t check;
	char *sl;

	for (s = com_searchpaths; s; s = s->next)
		if (!Q_strcasecmp(s->logicalpath, syspath))
			return true;
	file = VFSOS_Open(syspath, "rb");
	if (!file)
		return false;
	pak = FS_OpenPackByExtension(file, NULL, COM_SkipPath(syspath), syspath, "");
	if (!pak)
	{
		Con_Printf(CON_WARNING"fs_load: \"%s\" is not a readable package\n", COM_SkipPath(syspath));
		return false;
	}
	COM_StripExtension(COM_SkipPath(syspath), id, sizeof(id));
	Q_snprintfz(bsp, sizeof(bsp), "maps/%s.bsp", id);
	memset(&check, 0, sizeof(check));
	check.bsp = bsp;
	pak->EnumerateFiles(pak, NULL, FS_Addon_PackFileOk, &check);	//NULL: every member (fs_zip.c), not one directory level
	if (check.bad)
	{
		Con_Printf(CON_WARNING"%s: not mounted, it holds %i file%s a map package may not (%s)\n",
				   COM_SkipPath(syspath), check.bad, check.bad==1?"":"s", check.first);
		pak->ClosePath(pak);
		return false;
	}
	Q_strncpyz(dir, syspath, sizeof(dir));
	sl = strrchr(dir, '/');
	if (sl)
		*sl = 0;
	FS_AddPathHandleOrigin(&oldpaths, arg, syspath, pak, "",
		SPF_ADDON|SPF_COPYPROTECTED|SPF_PRIVATE|SPF_UNTRUSTED, 0, FSORIGIN_OSFILE, 0, 0, syspath, dir);
	return true;
}
#ifdef PACKAGE_Q1PAK
static const char *FS_Addon_QuakeAssetName(const char *name)
{
	static const char *const paths[][2] = {
		{"progs/player.md5mesh", "progs/wos_quake/player.md5mesh"},
		{"progs/player.md5anim", "progs/wos_quake/player.md5anim"},
		{"progs/player_00_00.lmp", "progs/wos_quake/player_00_00.lmp"},
		{"sound/weapons/ax1.wav", "sound/wos_quake/axe.wav"},
		{"sound/weapons/shotgn2.wav", "sound/wos_quake/shot.wav"},
		{"sound/player/land.wav", "sound/wos_quake/step.wav"},
		//FTESurf Patch 2914: his own voice (cl_quakeplayer.qc QP_Voice)
		{"sound/player/plyrjmp8.wav", "sound/wos_quake/jump.wav"},
		{"sound/player/pain1.wav", "sound/wos_quake/pain1.wav"},
		{"sound/player/pain2.wav", "sound/wos_quake/pain2.wav"},
		{"sound/player/pain3.wav", "sound/wos_quake/pain3.wav"},
		{"sound/player/pain4.wav", "sound/wos_quake/pain4.wav"},
		{"sound/player/pain5.wav", "sound/wos_quake/pain5.wav"},
		{"sound/player/pain6.wav", "sound/wos_quake/pain6.wav"},
		{"sound/player/axhit1.wav", "sound/wos_quake/axhit.wav"},
	};
	size_t i;
	for (i = 0; i < countof(paths); i++)
		if (!Q_strcasecmp(name, paths[i][0]))
			return paths[i][1];
	return NULL;
}

static qboolean FS_Addon_MountQuakePlayer(const char *syspath)
{
	char cssshared[MAX_OSPATH];
	searchpath_t *s, *oldpaths = NULL;
	searchpathfuncs_t *pak;
	vfsfile_t *file;
	flocation_t loc;

	for (s = com_searchpaths; s; s = s->next)
		if (!strcmp(s->purepath, FS_QUAKE_PLAYER))
			return true;
	file = VFSOS_Open(syspath, "rb");
	if (!file)
		return false;
	pak = FSPAK_LoadAssets(file, FS_QUAKE_PLAYER, FS_Addon_QuakeAssetName);
	if (!pak)
	{
		VFS_CLOSE(file);
		return false;
	}
	if (!pak->FindFile(pak, &loc, "progs/wos_quake/player.md5mesh", NULL) ||
	    !pak->FindFile(pak, &loc, "progs/wos_quake/player.md5anim", NULL) ||
	    !pak->FindFile(pak, &loc, "progs/wos_quake/player_00_00.lmp", NULL))
	{
		pak->ClosePath(pak);
		Con_Printf(CON_WARNING"fs_load: pak0.pak does not contain the remaster player assets\n");
		return false;
	}
	FS_AddPathHandleOrigin(&oldpaths, FS_QUAKE_PLAYER, syspath, pak, "",
		SPF_ADDON|SPF_COPYPROTECTED|SPF_PRIVATE|SPF_UNTRUSTED, 0, FSORIGIN_OSFILE, 0, 0, syspath, "");
	// CS:S puts blood materials and impact audio in its sibling Source packs,
	// not cstrike_pak. Use the built-in private media pack mount for those files.
	if (Sys_SteamHasFile(cssshared, sizeof(cssshared), "Counter-Strike Source/hl2", "hl2_misc_dir.vpk"))
	{
		FS_Addon_MountSourcePack(FS_QUAKE_PLAYER, cssshared, "hl2_misc_dir.vpk");
		FS_Addon_MountSourcePack(FS_QUAKE_PLAYER, cssshared, "hl2_textures_dir.vpk");
		FS_Addon_MountSourcePack(FS_QUAKE_PLAYER, cssshared, "hl2_sound_misc_dir.vpk");
	}
	return true;
}

#ifndef SERVERONLY
// The rocket launcher's own files from the player's Steam Quake, renamed into
// progs/wos_rl/<q1|qr>/ and sound/wos_rl/<q1|qr>/ so nothing else in either pak is reachable.
static const char *FS_Addon_RocketAsset(const char *name, const char *const (*paths)[2], size_t count)
{
	size_t i;
	for (i = 0; i < count; i++)
		if (!Q_strcasecmp(name, paths[i][0]))
			return paths[i][1];
	return NULL;
}
static const char *FS_Addon_RocketQ1Name(const char *name)
{
	static const char *const paths[][2] = {
		{"progs/v_rock2.mdl", "progs/wos_rl/q1/v_rock2.mdl"},
		{"progs/g_rock2.mdl", "progs/wos_rl/q1/g_rock2.mdl"},
		{"progs/missile.mdl", "progs/wos_rl/q1/missile.mdl"},
		{"progs/s_explod.spr", "progs/wos_rl/q1/s_explod.spr"},
		{"sound/weapons/sgun1.wav", "sound/wos_rl/q1/sgun1.wav"},
		{"sound/weapons/r_exp3.wav", "sound/wos_rl/q1/r_exp3.wav"},
	};
	return FS_Addon_RocketAsset(name, paths, countof(paths));
}
static const char *FS_Addon_RocketQRName(const char *name)
{
	static const char *const paths[][2] = {
		{"progs/v_rock2.md5mesh", "progs/wos_rl/qr/v_rock2.md5mesh"},
		{"progs/g_rock2.mdl", "progs/wos_rl/qr/g_rock2.mdl"},
		{"progs/v_rock2.md5anim", "progs/wos_rl/qr/v_rock2.md5anim"},
		{"progs/v_rock2_00_00.lmp", "progs/wos_rl/qr/v_rock2_00_00.lmp"},
		{"progs/missile.md5mesh", "progs/wos_rl/qr/missile.md5mesh"},
		{"progs/missile.md5anim", "progs/wos_rl/qr/missile.md5anim"},
		{"progs/missile_00_00.lmp", "progs/wos_rl/qr/missile_00_00.lmp"},
		{"progs/s_explod.spr", "progs/wos_rl/qr/s_explod.spr"},
		{"sound/weapons/sgun1.wav", "sound/wos_rl/qr/sgun1.wav"},
		{"sound/weapons/r_exp3.wav", "sound/wos_rl/qr/r_exp3.wav"},
	};
	return FS_Addon_RocketAsset(name, paths, countof(paths));
}

// One pak, its allowlist, and the file that proves the set is there. True when mounted (now or before).
static qboolean FS_Addon_MountRocketPak(const char *purepath, const char *syspath, const char *(*assetname)(const char *), const char *proof)
{
	searchpath_t *s, *oldpaths = NULL;
	searchpathfuncs_t *pak;
	vfsfile_t *file;
	flocation_t loc;

	for (s = com_searchpaths; s; s = s->next)
		if (!strcmp(s->purepath, purepath))
			return true;
	file = VFSOS_Open(syspath, "rb");
	if (!file)
		return false;
	pak = FSPAK_LoadAssets(file, purepath, assetname);
	if (!pak)
	{
		VFS_CLOSE(file);
		return false;
	}
	if (!pak->FindFile(pak, &loc, proof, NULL))
	{
		pak->ClosePath(pak);
		return false;
	}
	FS_AddPathHandleOrigin(&oldpaths, purepath, syspath, pak, "",
		SPF_ADDON|SPF_COPYPROTECTED|SPF_PRIVATE|SPF_UNTRUSTED, 0, FSORIGIN_OSFILE, 0, 0, syspath, "");
	return true;
}

// Bits: 1 Quake (id1 PAK0), 2 the remaster (rerelease/id1/pak0).
static int FS_Addon_MountRocketQuake(void)
{
	static const char *const q1paks[] = {"PAK0.PAK", "pak0.pak"};
	char dir[MAX_OSPATH], path[MAX_OSPATH];
	int found = 0;
	size_t i;

	for (i = 0; i < countof(q1paks) && !(found & 1); i++)
		if (Sys_SteamHasFile(dir, sizeof(dir), "Quake/id1", q1paks[i]) &&
		    Q_snprintfz(path, sizeof(path), "%s/%s", dir, q1paks[i]) < sizeof(path) &&
		    FS_Addon_MountRocketPak("quake-rocket", path, FS_Addon_RocketQ1Name, "progs/wos_rl/q1/v_rock2.mdl"))
			found |= 1;
	if (Sys_SteamHasFile(dir, sizeof(dir), "Quake/rerelease/id1", "pak0.pak") &&
	    Q_snprintfz(path, sizeof(path), "%s/pak0.pak", dir) < sizeof(path) &&
	    FS_Addon_MountRocketPak("quake-rocket-remaster", path, FS_Addon_RocketQRName, "progs/wos_rl/qr/v_rock2.md5mesh"))
		found |= 2;
	return found;
}
#endif
#endif

static void FS_Addon_MountEpisode(const char *momentum, const char *bundled, char *spec, char *installed)
{
	char syspath[MAX_OSPATH];
	if (momentum && FS_Addon_MountSourcePack(FS_MOMENTUM_BASE_SPEC, momentum, bundled))
		return;
	//An incomplete or absent Momentum install can use the corresponding Steam VPK.
	//Probe the actual archive, not the presence of a leftover game directory.
	if (Sys_SteamHasFile(syspath, sizeof(syspath), spec + sizeof("steam:") - 1, installed))
		FS_Addon_MountSourcePack(spec, syspath, installed);
}
static qboolean FS_Addon_MountSourceBase(const char *syspath)
{
	qboolean hl2 = syspath && FS_Addon_MountSourcePack(FS_MOMENTUM_BASE_SPEC, syspath, "hl2_dir.vpk");
	//Momentum's gameinfo.txt order is HL2, EP2, EP1. Keep episode variants below
	//HL2 so they fill gaps (e.g. surf_rampbug's tile/tilefloor010c) without overriding it.
	FS_Addon_MountEpisode(syspath, "ep2_dir.vpk", "steam:Half-Life 2/ep2", "ep2_pak_dir.vpk");
	FS_Addon_MountEpisode(syspath, "ep1_dir.vpk", "steam:Half-Life 2/episodic", "ep1_pak_dir.vpk");
	return hl2;
}

/*FTESurf Patch 889: Momentum's stand-ins for a game the player does not have: that game's prop
models with its own .phy, drawn as a grey hull (momentum/materials/models/placeholder).  For the 84
models the lobbies could not load, .phy bytes and .mdl hull bounds equal the real game's.  Momentum
mounts one only when its appid fails to mount (gameinfo.txt "fallback"), in that game's slot; ours
all sit below every other path (FS_AddPathHandle), so where two stand-ins share a model (cstrike and
csgo: 616 .phy, 614 differ) the earlier one in this list wins, not the game's own slot.
"Installed" is the game's own content pack, not its folder: an uninstall leaves cfg/ and custom/.*/
static cvar_t fs_standins = CVARFD("fs_standins", "1", CVAR_ARCHIVE, "Use grey stand-in props for missing TF2, CS:S, CS:GO and Portal 2 content. 0 never, 1 only if missing, 2 always. Needs fs_restart.");
static const struct {const char *pak, *game, *probe;} fs_standin[] =
{	//Momentum's gameinfo.txt order; csgo's probe is P679's pak01_dir.vpk over both layouts
	{"tf_placeholder.vpk",		"Team Fortress 2/tf",					"tf2_misc_dir.vpk"},
	{"cstrike_placeholder.vpk",	"Counter-Strike Source/cstrike",		"cstrike_pak_dir.vpk"},
	{"csgo_placeholder.vpk",	"Counter-Strike Global Offensive/csgo",	""},
	{"portal2_placeholder.vpk",	"Portal 2/portal2",						"pak01_dir.vpk"},
};
//FTESurf Patch 1925 (Lex, 29 Nov): an installed CS:S mounts itself, as Momentum's gameinfo mounts its cstrike_pak_dir.vpk.
//It came only from fs_addons.txt, so an install whose file lacks the line (an older one, or one fs_unload edited) drew every
//CS:S material and prop missing (surf_beginner, surf_cement) while P889's stand-in stood aside, the game being installed.
//Above Momentum's hl2_dir.vpk and below the listed games; a listed CS:S is already mounted (FS_Addon_Mount skips it).
static cvar_t fs_cssauto = CVARFD("fs_cssauto", "1", CVAR_ARCHIVE, "Always load Counter-Strike: Source content when it is installed. 1 on, 0 only if listed in your add-ons. Needs fs_restart.");
static qboolean FS_Addon_Mount(const char *arg, unsigned int loadstuff);
static void FS_Addon_AutoCSS(void)
{
	char gamepath[MAX_OSPATH], game[] = "Counter-Strike Source/cstrike", probe[] = "cstrike_pak_dir.vpk";
	if (fs_cssauto.ival && Sys_SteamHasFile(gamepath, sizeof(gamepath), game, probe))
		FS_Addon_Mount("steam:Counter-Strike Source/cstrike", ~0u);
}
//FTESurf Patch 1382: true when Momentum's hl2_dir.vpk is mounted (FS_RemountAddons' HL2 test).
//FTESurf Patch 2274: HL2's sound pack from whichever installed Source game ships it, so the surf cues (ramp
//slide, high-speed wind) and other stock HL2 sounds exist without HL2 or Momentum. A game folder mount reads
//only its own dir (CS:S = cstrike/, whose packs lack them) and lazy mounting may not mount a listed HL2 for
//the map. Each pack holds only sound/ (2970-3255 files, checked 12 Dec 2026). HL2's own copy is last: its
//game mount loads the same file. Private, lowest priority, client only; never with Momentum's hl2_dir.vpk.
static const char *const fs_hl2_sound_games[] = {"Counter-Strike Source/hl2", "GarrysMod/sourceengine",
	"Team Fortress 2/hl2", "Portal/hl2", "Source SDK Base 2013 Multiplayer/hl2", "Source SDK Base 2013 Singleplayer/hl2",
	"Half-Life 2/hl2"};
static void FS_Addon_AutoHL2Sounds(void)
{
	char dir[MAX_OSPATH];
	searchpath_t *s;
	int i;
	if (!fs_hl2_fallback.ival || isDedicated)
		return;
	for (s = com_searchpaths; s; s = s->next)
		if (!Q_strcasecmp(COM_SkipPath(s->logicalpath), "hl2_sound_misc_dir.vpk"))
			return;
	for (i = 0; i < countof(fs_hl2_sound_games); i++)
		if (Sys_SteamHasFile(dir, sizeof(dir), fs_hl2_sound_games[i], "hl2_sound_misc_dir.vpk") &&
			FS_Addon_MountSourcePack(va("steam:%s", fs_hl2_sound_games[i]), dir, "hl2_sound_misc_dir.vpk"))
		{
			Con_Printf("HL2 sound fallback: %s\n", fs_hl2_sound_games[i]);
			return;
		}
}

static qboolean FS_Addon_AutoSourceBase(void)
{
	char syspath[MAX_OSPATH], gamepath[MAX_OSPATH], game[MAX_OSPATH], probe[MAX_QPATH];
	int i;
	qboolean base, bundled;
	FS_Addon_AutoCSS();	//FTESurf Patch 1925
	bundled = FS_Addon_ResolveEx(FS_MOMENTUM_BASE_SPEC, syspath, sizeof(syspath), true);
	base = FS_Addon_MountSourceBase(bundled ? syspath : NULL);
	if (!base)
		FS_Addon_AutoHL2Sounds();	//FTESurf Patch 2274
	if (!bundled)
		return base;
	for (i = 0; i < countof(fs_standin) && fs_standins.ival; i++)
	{
		Q_strncpyz(game, fs_standin[i].game, sizeof(game));
		Q_strncpyz(probe, fs_standin[i].probe, sizeof(probe));
		if (fs_standins.ival == 2 || !Sys_SteamHasFile(gamepath, sizeof(gamepath), game, probe))
			FS_Addon_MountSourcePack(FS_MOMENTUM_BASE_SPEC, syspath, fs_standin[i].pak);
	}
	return base;
}

// The stock split packs have the same names in these games. Order by measured
// stock texture coverage, breaking ties explicitly; do not scan other games.
static const char *const fs_hl2_visual_games[] = {"Portal/hl2", "Counter-Strike Source/hl2", "Team Fortress 2/hl2", "GarrysMod/sourceengine"};
static const char *const fs_hl2_visual_paks[] = {"hl2_misc_dir.vpk", "hl2_textures_dir.vpk"};

static qboolean FS_Addon_HasHL2Visuals(void)
{
	searchpath_t *s;
	unsigned int seen = 0;
	int i;
	// Leave pre-existing stock mounts alone, including explicit absolute paths.
	for (s = com_searchpaths; s; s = s->next)
		if (!(s->flags & (SPF_ISDIR|SPF_HL2_VISUAL)))
			for (i = 0; i < countof(fs_hl2_visual_paks); i++)
				if (!Q_strcasecmp(COM_SkipPath(s->logicalpath), fs_hl2_visual_paks[i]))
					seen |= 1u << i;
	return seen == (1u << countof(fs_hl2_visual_paks)) - 1;
}

// This private VPK mode admits only materials; a stock/old plugin refuses it.
// Open split VMT/VTF archives as a unit. Never search the game directory itself.
static qboolean FS_OpenVisualPacks(const char *dir, const char *const *names, int count,
	char paths[][MAX_OSPATH], searchpathfuncs_t **paks)
{
	searchpathfuncs_t *parent = VFSOS_OpenPath(NULL, NULL, dir, dir, "");
	int i;
	if (!parent)
		return false;
	for (i = 0; i < count; i++)
	{
		if (Q_snprintfz(paths[i], MAX_OSPATH, "%s/%s", dir, names[i]))
			break;
		paks[i] = FS_OpenPackByExtension(VFSOS_Open(paths[i], "rb"), parent, names[i], paths[i], ":ftesurf-hl2-visual:");
		if (!paks[i])
			break;
	}
	parent->ClosePath(parent);
	if (i == count)
		return true;
	while (i-- > 0)
		paks[i]->ClosePath(paks[i]);
	return false;
}

static qboolean FS_Addon_TryHL2Visuals(const char *game)
{
	char dir[MAX_OSPATH], paths[countof(fs_hl2_visual_paks)][MAX_OSPATH];
	searchpathfuncs_t *paks[countof(fs_hl2_visual_paks)];
	searchpath_t *oldpaths = NULL;
	int i;

	if (!Sys_SteamHasFile(dir, sizeof(dir), game, fs_hl2_visual_paks[1]) ||
		!FS_OpenVisualPacks(dir, fs_hl2_visual_paks, countof(paks), paths, paks))
		return false;
	for (i = 0; i < countof(paks); i++)
		FS_AddPathHandleOrigin(&oldpaths, va("steam:%s/%s", game, fs_hl2_visual_paks[i]), paths[i], paks[i], "",
			SPF_ADDON|SPF_COPYPROTECTED|SPF_PRIVATE|SPF_UNTRUSTED|SPF_HL2_VISUAL, 0, FSORIGIN_OSFILE, 0, 0, paths[i], dir);
	Cvar_ForceSet(&fs_hl2_provider, game);
	Con_Printf("HL2 visual fallback: %s (materials only)\n", game);
	return true;
}

static void FS_Addon_AutoHL2Visuals(qboolean momentum)
{
	int i;
	Cvar_ForceSet(&fs_hl2_provider, "");
	if (!fs_hl2_fallback.ival || isDedicated || momentum || FS_Addon_HasHL2Visuals())
		return;
	for (i = 0; i < countof(fs_hl2_visual_games); i++)
		if (FS_Addon_TryHL2Visuals(fs_hl2_visual_games[i]))
			break;
}

static qboolean fs_addon_nosiblings;	//P1656: set around a GoldSrc map's Half-Life mounts
static qboolean FS_Addon_Mount(const char *arg, unsigned int loadstuff)
{
	char syspath[MAX_OSPATH];
	searchpath_t *s, *oldpaths = NULL;
	searchpathfuncs_t *handle;

	if (!FS_Addon_Resolve(arg, syspath, sizeof(syspath)))
		return false;
	if (!strcmp(arg, FS_QUAKE_PLAYER))
	{
#ifdef PACKAGE_Q1PAK
		return FS_Addon_MountQuakePlayer(syspath);
#else
		return false;
#endif
	}
	if (!Q_strcasecmp(arg, FS_MOMENTUM_BASE_SPEC))
		return FS_Addon_MountSourceBase(syspath);	//old generated deps and saved mounts
	if (!Q_strcasecmp(COM_GetFileExtension(syspath, NULL), ".pk3"))
		return FS_Addon_MountPack(arg, syspath);	//P1656

	for (s = com_searchpaths; s; s = s->next)	//skip if already mounted
		if (!Q_strcasecmp(s->logicalpath, syspath))
			return true;

	handle = VFSOS_OpenPath(NULL, NULL, syspath, syspath, "");
	if (!handle)
	{
		Con_Printf(CON_WARNING"fs_load: could not open \"%s\"\n", syspath);
		return false;
	}
	//SPF_ADDON => appended at the TAIL (lowest priority); COPYPROTECTED+PRIVATE => not networked/redistributed.
	FS_AddPathHandleOrigin(&oldpaths, arg, syspath, handle, "", SPF_ADDON|SPF_COPYPROTECTED|SPF_PRIVATE|SPF_ISDIR, loadstuff, FSORIGIN_DIRECTORY, 0, 0, syspath, "");

	//nettest: also mount the sibling <syspath>_downloads (Steam/GoldSrc downloads custom
	//content there, e.g. cstrike -> cstrike_downloads) at the same low addon priority, so
	//downloaded maps + their assets load with the game.  Only when it exists + isn't already
	//mounted -- VFSOS_OpenPath does NOT validate the dir, so probe it first with the same
	//cancel-on-first-entry Sys_EnumerateFiles trick FS_DirHasContent uses (portable, Win32-safe).
	{
		char dlpath[MAX_OSPATH];
		searchpath_t *ds;
		searchpathfuncs_t *dlhandle;
		Q_snprintfz(dlpath, sizeof(dlpath), "%s_downloads", syspath);
		if (!fs_addon_nosiblings && !Sys_EnumerateFiles(dlpath, "*", FS_DirDoesHaveGame, NULL, NULL))	//returns false => callback cancelled => dir has >=1 entry
		{
			for (ds = com_searchpaths; ds; ds = ds->next)
				if (!Q_strcasecmp(ds->logicalpath, dlpath))
					break;
			if (!ds)
			{
				dlhandle = VFSOS_OpenPath(NULL, NULL, dlpath, dlpath, "");
				if (dlhandle)
					FS_AddPathHandleOrigin(&oldpaths, arg, dlpath, dlhandle, "", SPF_ADDON|SPF_COPYPROTECTED|SPF_PRIVATE|SPF_ISDIR, loadstuff, FSORIGIN_DIRECTORY, 0, 0, dlpath, "");
			}
		}
	}
	return true;
}

//=================================================================
//ftesurf (P183): FS_Addon_Unmount -- hand an addon game's searchpaths back
//=================================================================
// Until now nothing could un-mount an addon short of `fs_unload`, which edits
// fs_addons.txt and does a whole fs_restart -- an FS_ReloadPackFilesFlags that
// unconditionally arms the shader RESCAN (fs.c, shader_rescan_needed), four
// COM_EnumerateFiles wildcard walks over the entire index.  So a session that
// visited one TF2 map and then one CS:GO map carried both packs, 250k files,
// for the rest of the session.  Measured: loading surf_tensor2 with TF2 still
// mounted from surf_utopia takes 8619ms; loading it with CS:GO alone takes
// 2778ms.  Carrying the pack the incoming map does NOT want is most of that.
//
// This is COM_FlushTempoaryPacks' shape, and deliberately so -- that function
// unlinks a searchpath, ClosePath()es it and Z_Free()s it on EVERY map change
// already, under exactly these two locks, so the lifetime rules are settled
// engine behaviour rather than something invented here:
//   * COM_WorkerLock() stops the loader threads touching files mid-unlink.
//   * Both refcounted archive handlers (fs_zip.c, fs_vpk.c) keep the underlying
//     pack alive while any vfsfile_t inside it is still open, so ClosePath on a
//     pack someone is mid-read of decrements rather than frees.
//   * com_purepaths is dropped because the nextpure chain would otherwise keep
//     a pointer to the freed searchpath.
//   * FS_FlushFSHashReally (NOT ...HashFull, which only sets a flag and leaves
//     the freed pack's buckets linked -- the Patch 27 dangling-bucket path) NULs
//     every bucket and frees the bucket blocks.  We already hold the mutex, so
//     it is called with domutexes=false.
//
// MATCHING: an FS_Addon_Mount(spec) call adds more than one searchpath -- the
// gamedir itself, every sub-package FS_AddDataFiles found inside it (logicalpath
// "<syspath>/<pak>", FS_AddSingleDataFile builds it from parentdesc), the
// "<syspath>_downloads" sibling with its own sub-packages, and FS_Addon_MountHD's
// "<syspath>_hd".  So the match is a prefix followed by end-of-string, '/', '\'
// or '_', which covers exactly that family and cannot swallow a neighbouring
// game (".../tf" must not match ".../tf2").
static qboolean FS_Addon_IsFamily(const searchpath_t *sp, const char *syspath, size_t len)
{
	char c;
	if (!(sp->flags & SPF_ADDON))
		return false;	//never the mod, the basedir, or anything mounted at high priority
	if (len >= sizeof(sp->logicalpath))
		return false;
	if (Q_strncasecmp(sp->logicalpath, syspath, len))
		return false;
	c = sp->logicalpath[len];
	return (c == 0 || c == '/' || c == '\\' || c == '_');
}
static int FS_Addon_Unmount(const char *syspath)
{
	searchpath_t *sp, **link;
	size_t len;
	int removed = 0;

	COM_AssertMainThread("FS_Addon_Unmount");

	if (!syspath || !*syspath)
		return 0;
	len = strlen(syspath);
	if (!com_searchpaths || !fs_thread_mutex)
		return 0;	//already shut down

	COM_WorkerLock();
	Sys_LockMutex(fs_thread_mutex);

	link = &com_searchpaths;
	while (*link)
	{
		sp = *link;
		if (FS_Addon_IsFamily(sp, syspath, len))
		{
			*link = sp->next;
			com_purepaths = NULL;

			sp->handle->ClosePath(sp->handle);
			Z_Free(sp);
			removed++;
		}
		else
			link = &sp->next;
	}

	if (removed)
		FS_FlushFSHashReally(false);	//mutex already held

	Sys_UnlockMutex(fs_thread_mutex);
	COM_WorkerUnlock();
	return removed;
}
//FTESurf Patch 1656: move these mounted addons, in the order given, ahead of every other addon (still below the
//mod's own paths). A GoldSrc map's sound/x.wav or models/x.mdl must not be answered by a Source game's file.
static void FS_Addon_Raise(char paths[][MAX_OSPATH], int count)
{
	searchpath_t *sp, **link, *up = NULL, **tail = &up;
	size_t len;
	int i;

	COM_AssertMainThread("FS_Addon_Raise");
	if (!com_searchpaths || !fs_thread_mutex)
		return;

	COM_WorkerLock();
	Sys_LockMutex(fs_thread_mutex);
	//already in place: each family's nodes, in order, right after the mod's own paths, and none further down
	for (link = &com_searchpaths; *link && !((*link)->flags & SPF_ADDON); )
		link = &(*link)->next;
	for (sp = *link, i = 0; i < count; i++)
		for (len = strlen(paths[i]); sp && len && FS_Addon_IsFamily(sp, paths[i], len); )
			sp = sp->next;
	for (; sp; sp = sp->next)
	{
		for (i = 0; i < count; i++)
			if (*paths[i] && FS_Addon_IsFamily(sp, paths[i], strlen(paths[i])))
				break;
		if (i < count)
			break;
	}
	if (!sp)
	{
		Sys_UnlockMutex(fs_thread_mutex);
		COM_WorkerUnlock();
		return;
	}
	for (i = 0; i < count; i++)
	{
		len = strlen(paths[i]);
		if (!len)
			continue;
		for (link = &com_searchpaths; *link; )
		{
			sp = *link;
			if (FS_Addon_IsFamily(sp, paths[i], len))
			{
				*link = sp->next;
				sp->next = NULL;
				*tail = sp;
				tail = &sp->next;
			}
			else
				link = &sp->next;
		}
	}
	if (up)
	{
		for (link = &com_searchpaths; *link && !((*link)->flags & SPF_ADDON); )
			link = &(*link)->next;
		*tail = *link;
		*link = up;
		FS_FlushFSHashReally(false);	//depths moved
		fs_listgen++;
	}
	Sys_UnlockMutex(fs_thread_mutex);
	COM_WorkerUnlock();
}

//nettest: mount `spec`'s HIGH-DEFINITION sibling ("<spec>_hd") if fs_hdmodels is set.
//
//MUST be called immediately BEFORE mounting `spec` itself.  Every addon searchpath is
//appended at the tail in call order (FS_Addon_Mount's SPF_ADDON), so mounting HD first is
//the only way it can outrank the base game it exists to override - which is precisely why
//`fs_load steam:Half-Life/valve_hd` cannot do this job: FS_Addon_SaveList appends the new
//line at the END of fs_addons.txt, i.e. BELOW valve.
//
//PROBED, not merely resolved.  FS_Addon_Resolve succeeds for "steam:Half-Life/valve_hd"
//purely because the STEAM GAME exists, and VFSOS_OpenPath does not validate the directory
//either (see the _downloads note in FS_Addon_Mount) - so without the probe every game
//without an HD pack would mount a phantom empty searchpath apiece.  Same cancel-on-first-
//entry trick the _downloads sibling uses: Sys_EnumerateFiles returning false means the
//callback cancelled, i.e. the directory has at least one entry.
static void FS_Addon_MountHD(const char *spec, unsigned int loadstuff)
{
	char hdspec[MAX_OSPATH], hdpath[MAX_OSPATH];
	if (!fs_hdmodels.ival)
		return;
	Q_snprintfz(hdspec, sizeof(hdspec), "%s_hd", spec);
	//QUIET: this spec is the engine's guess, not the user's request.  Most games have no
	//_hd sibling and never will, so a warning per absent pack per boot is pure noise.
	if (!FS_Addon_ResolveEx(hdspec, hdpath, sizeof(hdpath), true))
		return;
	if (Sys_EnumerateFiles(hdpath, "*", FS_DirDoesHaveGame, NULL, NULL))
		return;						//no such directory / empty
	if (FS_Addon_Mount(hdspec, loadstuff))
		Con_DPrintf("fs_load: mounted HD pack \"%s\"\n", hdspec);
}

/*
FTESurf Patch 875: a Source game's LOOSE files sink below every pack, as Momentum mounts them.
Momentum's gameinfo mounts cstrike_pak_dir.vpk and cstrike/download, never cstrike's loose
materials; ours put the whole cstrike dir above HL2 and Momentum's mount/hl2_dir.vpk, so Lex's
community-pack cstrike/materials/dev/water_normal.vtf (1024^2, one frame) replaced HL2's animated
256^2 one on 835 of 1,926 maps.  Census of his mounts: the 5 dev/water*.vtf are the only files
in cstrike's loose dirs that a lower pack also has (plus 10 hl2 scripts/ files nothing reads yet).
A loose dir is a Source game's when one of its own *_dir.vpk is mounted; the packs keep their
order.  Boot and fs_restart only: FS_RemountAddons runs at the end of FS_ReloadPackFilesFlags,
after COM_WorkerFullSync, so no loader walks the list.  Never after an automount: a game mounted
mid-session only appends, so no winner a loaded model or the P197 cache relied on moves.
*/
static cvar_t fs_sourceloose = CVARFD("fs_sourceloose", "1", CVAR_ARCHIVE, "Order of loose Source game files versus packs, as Momentum Mod does. 1 packs win, 0 loose files win. Needs fs_restart.");
static qboolean FS_Addon_IsSourceLoose(const searchpath_t *sp)
{
	const searchpath_t *s;
	const char *q;
	size_t len = strlen(sp->logicalpath), l2;
	while (len && (sp->logicalpath[len-1] == '/' || sp->logicalpath[len-1] == '\\'))
		len--;	//an absolute fs_addons.txt line may end in a separator
	if ((sp->flags & (SPF_ADDON|SPF_ISDIR)) != (SPF_ADDON|SPF_ISDIR) || !len)
		return false;
	for (s = com_searchpaths; s; s = s->next)
	{
		if (s == sp || (s->flags & SPF_ISDIR) || !(s->flags & SPF_ADDON))
			continue;
		q = s->logicalpath + len;
		l2 = strlen(s->logicalpath);
		if (l2 <= len + 8 || Q_strncasecmp(s->logicalpath, sp->logicalpath, len) || (*q != '/' && *q != '\\'))
			continue;
		while (*q == '/' || *q == '\\')
			q++;	//"<dir>/x_dir.vpk" or "<dir>//x_dir.vpk", never deeper
		if (!strchr(q, '/') && !strchr(q, '\\') && !Q_strcasecmp(s->logicalpath + l2 - 8, "_dir.vpk"))
			return true;
	}
	return false;
}
static void FS_Addon_SinkSourceLoose(void)
{
	searchpath_t *sp, **link, *sunk = NULL, **tail = &sunk;
	qboolean loose = false;
	if (!fs_sourceloose.ival)
		return;
	for (sp = com_searchpaths; sp; sp = sp->next)	//already in order: no rehash
	{
		if (FS_Addon_IsSourceLoose(sp))
			loose = true;
		else if (loose)
			break;
	}
	if (!sp)
		return;
	for (link = &com_searchpaths; *link; )
	{
		sp = *link;
		if (FS_Addon_IsSourceLoose(sp))
		{
			*link = sp->next;
			sp->next = NULL;
			*tail = sp;
			tail = &sp->next;
			Con_DPrintf("fs_load: \"%s\" loose files rank below every pack\n", sp->logicalpath);
		}
		else
			link = &sp->next;
	}
	if (!sunk)
		return;
	*link = sunk;
	com_fschanged = true;	//depths moved; the next lookup rebuilds the hash
	fs_listgen++;
}
//FTESurf Patch 889: the stand-ins back to the very end, below the loose dirs P875 just sank.
//Same window as FS_Addon_SinkSourceLoose: boot and fs_restart only.
static void FS_Addon_SinkStandIns(void)
{
	searchpath_t *sp, **link, *sunk = NULL, **tail = &sunk;
	qboolean seen = false;
	for (sp = com_searchpaths; sp; sp = sp->next)	//already last: no rehash
	{
		if (FS_IsStandInPack(sp->logicalpath, sp->flags))
			seen = true;
		else if (seen)
			break;
	}
	if (!sp)
		return;
	for (link = &com_searchpaths; *link; )
	{
		sp = *link;
		if (FS_IsStandInPack(sp->logicalpath, sp->flags))
		{
			*link = sp->next;
			sp->next = NULL;
			*tail = sp;
			tail = &sp->next;
		}
		else
			link = &sp->next;
	}
	if (!sunk)
		return;
	*link = sunk;
	com_fschanged = true;
	fs_listgen++;
}

//(re)mount every game listed in <gamedir>/fs_addons.txt.  Called at the end of
//each searchpath rebuild so addon games survive fs_restart / gamedir changes.
static void FS_RemountAddons(unsigned int loadstuff)
{
	char *file, *line, *nl, *e;
	int steamfails = 0;	//ftesurf (P276)
	char missing[1024];	//FTESurf Patch 1382
	qboolean hl2missing = false, momentum;

	*missing = 0;

	file = FS_LoadMallocFile(FS_ADDONS_FILE, NULL);
	if (!file)
	{
		Cvar_ForceSet(&fs_addons_missing, "");
		FS_Addon_AutoHL2Visuals(FS_Addon_AutoSourceBase());
		return;
	}
	for (line = file; line && *line; line = nl)
	{
		nl = strchr(line, '\n');
		if (nl)
			*nl++ = 0;
		while (*line == ' ' || *line == '\t' || *line == '\r')
			line++;
		for (e = line + strlen(line); e > line && (e[-1]==' '||e[-1]=='\t'||e[-1]=='\r'); )
			*--e = 0;
		if (!*line || line[0]=='#' || (line[0]=='/'&&line[1]=='/'))
			continue;
		FS_Addon_MountHD(line, loadstuff);	//nettest: above its own base game, see the helper
		if (FS_Addon_Mount(line, loadstuff))
			Con_DPrintf("fs_load: re-mounted addon \"%s\"\n", line);
		else if (!strncmp(line, "steam:", 6))
		{
			steamfails++;	//ftesurf (P276): a Steam game the resolver could not see
			if (!Q_strcasecmp(line, "steam:Half-Life 2/hl2"))
				hl2missing = true;	//said below, unless Momentum's hl2_dir.vpk stands in
			else
			{
				if (*missing)
					Q_strncatz(missing, ", ", sizeof(missing));
				Q_strncatz(missing, line+6, sizeof(missing));
			}
		}
	}
	BZ_Free(file);
	if (steamfails)
		FS_SteamHint();
	//below user-ordered games, before any map asset loads.  P1382 reviews 2-3: when its hl2_dir.vpk
	//mounts, a missing HL2 is not news.
	momentum = FS_Addon_AutoSourceBase();
	FS_Addon_AutoHL2Visuals(momentum);
	// A visual fallback does not satisfy a full game (models/physics remain absent).
	if (!momentum && hl2missing)
	{
		if (*missing)
			Q_strncatz(missing, ", ", sizeof(missing));
		Q_strncatz(missing, "Half-Life 2/hl2", sizeof(missing));
	}
	Cvar_ForceSet(&fs_addons_missing, missing);
	FS_Addon_SinkSourceLoose();	//FTESurf Patch 875
	FS_Addon_SinkStandIns();	//FTESurf Patch 889
}

//=================================================================
//nettest (P25): lazy on-demand addon mounting + offline map index
//=================================================================
// FS_IndexAddonMaps writes cfg/maps_index.txt: one "<sourcespec>\t<mapname>" line per map, built by
// READDIR'ing each fs_addons.txt game's maps/ folder OFFLINE (maps are loose .bsp/.d3dbsp — no archive
// mount, no BuildHash) + the mod's own maps. The create-server menu lists from that, tagged by the true
// source game (so CS:S and CS1.6 same-named maps are distinct). Nothing external is mounted at boot.
// On map-select the menu calls `fs_useaddons <spec>...` to mount only that game (+ deps), then `map`.
//quakers: lives in cfg/ with the rest of the mod's generated state. The menu reads it through
//QC fopen, which only reaches data/ and cfg/ (see QC_FixFileName), so this cannot move freely.
#define FS_MAPS_INDEX "cfg/maps_index.txt"

typedef struct { char *buf; size_t len, max; const char *tag; const char *gamedir; } fsmapidx_t;
static int QDECL FS_IndexMap_Visit(const char *fname, qofs_t fsize, time_t mtime, void *parm, searchpathfuncs_t *spath)
{
	fsmapidx_t *ctx = parm;
	const char *base = fname, *s;
	char mapname[MAX_QPATH], *dot;
	char line[MAX_OSPATH];
	size_t i, n;

	for (s = fname; *s; s++)			//basename (strip any "maps/" dir prefix)
		if (*s == '/' || *s == '\\')
			base = s+1;
	Q_strncpyz(mapname, base, sizeof(mapname));
	dot = strrchr(mapname, '.');		//strip the extension
	if (dot)
		*dot = 0;
	if (!*mapname)
		return true;
	for (i = 0; mapname[i]; i++)			//lowercase
		if (mapname[i] >= 'A' && mapname[i] <= 'Z')
			mapname[i] += 'a'-'A';

	Q_snprintfz(line, sizeof(line), "%s\t%s\n", ctx->tag, mapname);
	n = strlen(line);
	if (ctx->len + n + 1 > ctx->max)
	{
		ctx->max = (ctx->len + n + 1) * 2 + 4096;
		ctx->buf = BZ_Realloc(ctx->buf, ctx->max);
	}
	memcpy(ctx->buf + ctx->len, line, n);
	ctx->len += n;
	ctx->buf[ctx->len] = 0;
	return true;
}

//peek inside one archive (CoD ships its maps in .iwd/.pk3 zips) for maps/, WITHOUT mounting it (no
//global-hash insertion -- just the central directory).  Tagged with the same source game.
static int QDECL FS_IndexArchive_Visit(const char *fname, qofs_t fsize, time_t mtime, void *parm, searchpathfuncs_t *spath)
{
	fsmapidx_t *ctx = parm;
	char archpath[MAX_OSPATH];
	vfsfile_t *vf;
	searchpathfuncs_t *handle;

	Q_snprintfz(archpath, sizeof(archpath), "%s/%s", ctx->gamedir, fname);
	vf = VFSOS_Open(archpath, "rb");
	if (!vf)
		return true;
	handle = FS_OpenPackByExtension(vf, NULL, archpath, archpath, "");	//owns vf; closes it itself on failure
	if (handle)
	{
		handle->EnumerateFiles(handle, "maps/*.bsp",    FS_IndexMap_Visit, ctx);
		handle->EnumerateFiles(handle, "maps/*.d3dbsp", FS_IndexMap_Visit, ctx);
		handle->EnumerateFiles(handle, "maps/mp/*.bsp",    FS_IndexMap_Visit, ctx);	//CoD MP maps inside the zip live under maps/mp/
		handle->EnumerateFiles(handle, "maps/mp/*.d3dbsp", FS_IndexMap_Visit, ctx);
		handle->ClosePath(handle);
	}
	return true;
}

//like COM_EnumerateFiles but SKIPS fs_load addon games, so the mod's own maps are never mis-tagged with
//an addon spec (and an already-mounted on-demand game doesn't leak into the gid-1 "Net" list).
static void FS_EnumerateNonAddonFiles(const char *match, int (QDECL *func)(const char*, qofs_t, time_t, void*, searchpathfuncs_t*), void *parm)
{
	searchpath_t *search;
	for (search = com_searchpaths; search; search = search->next)
	{
		if (search->flags & SPF_ADDON)
			continue;
		if (FS_MayHold(search, match) && !search->handle->EnumerateFiles(search->handle, match, func, parm))
			break;
	}
}

void FS_IndexAddonMaps(void)
{
	fsmapidx_t ctx;
	char *file, *line, *nl, *e;
	char syspath[MAX_OSPATH];

	ctx.buf = NULL; ctx.len = 0; ctx.max = 0;

	//1. mod + FTE-base maps (NOT addon paths) -> tagged with the ACTIVE GAMEDIR, which is what the
	//create-server menu matches on to fill its own "Net" tab (gid 1).
	//
	//This was a hardcoded "nettest" and so did NOT follow the nettest->quakers gamedir rename: every
	//one of the mod's own maps kept the stale tag, the menu's create_server_map_game() stopped
	//recognising them, and they silently fell through to its HL2 default -- the Net tab came up
	//empty even though the maps were indexed fine.  Deriving it from gamedirfile means a future
	//rename can never desync the two again.
	ctx.tag = *gamedirfile ? gamedirfile : "quakers";
	FS_EnumerateNonAddonFiles("maps/*.bsp", FS_IndexMap_Visit, &ctx);

	//2. each fs_addons.txt game's maps, enumerated OFFLINE (resolve the dir, readdir maps/, no mount).
	file = FS_LoadMallocFile(FS_ADDONS_FILE, NULL);
	if (file)
	{
		for (line = file; line && *line; line = nl)
		{
			nl = strchr(line, '\n');
			if (nl)
				*nl++ = 0;
			while (*line == ' ' || *line == '\t' || *line == '\r')
				line++;
			for (e = line + strlen(line); e > line && (e[-1]==' '||e[-1]=='\t'||e[-1]=='\r'); )
				*--e = 0;
			if (!*line || line[0]=='#' || (line[0]=='/'&&line[1]=='/'))
				continue;
			if (!FS_Addon_Resolve(line, syspath, sizeof(syspath)))
				continue;	//game not installed -> just no maps for it
			ctx.tag = line;
			ctx.gamedir = syspath;
			//loose maps (GoldSrc/Source ship maps as loose .bsp files)
			Sys_EnumerateFiles(va("%s/maps", syspath), "*.bsp",    FS_IndexMap_Visit, &ctx, NULL);
			Sys_EnumerateFiles(va("%s/maps", syspath), "*.d3dbsp", FS_IndexMap_Visit, &ctx, NULL);
			//CoD multiplayer maps live in a maps/mp/ SUBFOLDER (e.g. mp_harbor.bsp); the visitor strips
			//the dir prefix so they still index under the bare name "mp_harbor"
			Sys_EnumerateFiles(va("%s/maps/mp", syspath), "*.bsp",    FS_IndexMap_Visit, &ctx, NULL);
			Sys_EnumerateFiles(va("%s/maps/mp", syspath), "*.d3dbsp", FS_IndexMap_Visit, &ctx, NULL);
			//archived maps (CoD ships maps inside .iwd/.pk3 zips) -- peek each archive's maps/ dir
			Sys_EnumerateFiles(syspath, "*.iwd", FS_IndexArchive_Visit, &ctx, NULL);
			Sys_EnumerateFiles(syspath, "*.pk3", FS_IndexArchive_Visit, &ctx, NULL);
			Sys_EnumerateFiles(syspath, "*.pk4", FS_IndexArchive_Visit, &ctx, NULL);
			Sys_EnumerateFiles(syspath, "*.pak", FS_IndexArchive_Visit, &ctx, NULL);

			//nettest: also index the sibling <syspath>_downloads — Steam/GoldSrc downloads
			//custom content (maps) there (e.g. cstrike -> cstrike_downloads).  Tagged with the
			//SAME game so its maps land on the same menu tab; Sys_EnumerateFiles silently
			//no-ops when the sibling doesn't exist.
			{
				char dlpath[MAX_OSPATH];
				Q_snprintfz(dlpath, sizeof(dlpath), "%s_downloads", syspath);
				ctx.gamedir = dlpath;
				Sys_EnumerateFiles(va("%s/maps", dlpath), "*.bsp",    FS_IndexMap_Visit, &ctx, NULL);
				Sys_EnumerateFiles(va("%s/maps", dlpath), "*.d3dbsp", FS_IndexMap_Visit, &ctx, NULL);
				Sys_EnumerateFiles(va("%s/maps/mp", dlpath), "*.bsp",    FS_IndexMap_Visit, &ctx, NULL);
				Sys_EnumerateFiles(va("%s/maps/mp", dlpath), "*.d3dbsp", FS_IndexMap_Visit, &ctx, NULL);
				Sys_EnumerateFiles(dlpath, "*.iwd", FS_IndexArchive_Visit, &ctx, NULL);
				Sys_EnumerateFiles(dlpath, "*.pk3", FS_IndexArchive_Visit, &ctx, NULL);
				Sys_EnumerateFiles(dlpath, "*.pk4", FS_IndexArchive_Visit, &ctx, NULL);
				Sys_EnumerateFiles(dlpath, "*.pak", FS_IndexArchive_Visit, &ctx, NULL);
			}
		}
		BZ_Free(file);
	}

	FS_WriteFile(FS_MAPS_INDEX, ctx.buf ? ctx.buf : "", (int)ctx.len, FS_GAMEONLY);
	Con_DPrintf("fs_indexmaps: wrote %s (%u bytes)\n", FS_MAPS_INDEX, (unsigned)ctx.len);
	if (ctx.buf)
		BZ_Free(ctx.buf);
}

//ftesurf (Patch 481): fs_load, fs_unload, fs_useaddons, fs_steamlibs, fs_cache_clear
//and fs_indexmaps mount, save or delete on the host, and a server's stufftext or a
//csprogs/menu localcmd runs at INSECURE -- so a server could mount any folder and
//save it to fs_addons.txt.  Refused there, as FS_ChangeMod_f refuses; typed or exec'd
//locally they run as before.
static qboolean FS_RefuseInsecure(void)
{
	if (!Cmd_IsInsecure())
		return false;
	Con_Printf("Blocking insecure command: %s %s\n", Cmd_Argv(0), Cmd_Args());
	return true;
}

static void FS_IndexMaps_f(void)
{
	if (FS_RefuseInsecure())
		return;
	FS_IndexAddonMaps();
	Con_Printf("fs_indexmaps: %s rebuilt\n", FS_MAPS_INDEX);
}

//fs_useaddons <spec> [<spec> ...] — ADD-ONLY mount of the given on-demand game(s). Each spec is mounted
//via FS_Addon_Mount, which resolves steam:/abs/rel, dup-skips an already-mounted path, appends it at the
//LOWEST priority and BuildHashes the new files. It NEVER frees or rebuilds the searchpaths, so it is safe
//to call while a map / the menu backdrop server is loaded (a rebuild would dangle the loaded content ->
//crash). Games accumulate for the session (never unmounted mid-session). Quote specs with spaces
//("steam:Half-Life 2/hl2"). Run before a `map` command (same command-buffer, FIFO) so the load sees it.
static void FS_UseAddons_f(void)
{
	int i, argc = Cmd_Argc();
	if (FS_RefuseInsecure())
		return;
	if (!fs_lazyaddons.ival)
	{	//eager mode: fs_addons.txt is already all-mounted; nothing to add.
		Con_DPrintf("fs_useaddons: ignored (fs_lazyaddons 0)\n");
		return;
	}
	if (!fs_thread_mutex || Sys_LockMutex(fs_thread_mutex))	//BuildHash mutates filesystemhash
	{
		for (i = 1; i < argc; i++)
		{
			const char *spec = Cmd_Argv(i);
			if (*spec)
			{
				//nettest: HD sibling first, for the ordering reason in FS_Addon_MountHD.
				//This is the path that matters in the default configuration - fs_lazyaddons
				//is 1, so a game normally reaches the searchpaths through here and not
				//through FS_RemountAddons at all.
				FS_Addon_MountHD(spec, ~0u);
				FS_Addon_Mount(spec, ~0u);	//add-only, dup-safe (~0u = load everything, same as the fs_load command)
			}
		}
		FS_Addon_AutoSourceBase();
		if (fs_thread_mutex)
			Sys_UnlockMutex(fs_thread_mutex);
	}
}

//=================================================================
//ftesurf (P175): per-map asset packs, mounted only for the maps that need one
//=================================================================
// fs_addons.txt mounts Momentum, CS:S and HL2 at boot and deliberately leaves
// CS:GO and TF2 out: those two are 85% of every file the engine indexes and
// cost 13 seconds of EVERY launch.  That trade is right and it has a cost --
// 104 of the 1409 maps in the library need one of them anyway (62 CS:GO, 42
// TF2, measured from the BSPs themselves), and until now the only way to find
// out which was to load the map, see a checkerboard, and read the console.
//
// data/mapdeps.txt is the answer, computed offline by tools/mapdeps.py out of
// each map's own texdata string lump: one "dep <mapname> <spec>" line per map
// whose materials do not all resolve against the packs we already mount.  Read
// here, one map load before anything of that map is located.
//
// The mount is the same add-only FS_Addon_Mount that fs_useaddons uses. It
// appends at lowest priority and never frees a searchpath, which is the whole
// reason it is safe to call at this point rather than only at boot -- see the
// crash note on FS_UseAddons_f.  Lowest priority also means a CS:GO texture
// can never outrank the CS:S or Momentum one a surf map was built against,
// which is the ordering fs_addons.txt's own comments insist on.
//
// NOT CACHED, deliberately: it is five kilobytes once per map load, and
// caching it would mean a freshly rebuilt index needed a restart to matter.
// Same shape as fs_addons.txt on purpose -- plain text in the mod's own tree,
// written by a tool and read by the engine.
//
// ftesurf (P183): the list is COLLECTED first and mounted second, because a map
// may name more than one pack, so "which packs does this map want" is not known
// until every dep line has been read.
//
// ftesurf (P184): the DROP pass does not happen here.  It used to, and that was
// wrong twice over:
//
//   * SV_Map_f calls us at sv_ccmds.c:1026, which is BEFORE the COM_FCheckExists
//     extension loop that decides whether the map exists at all.  While mounting
//     was purely additive that ordering was harmless -- a mistyped `map` name
//     just left a spare pack mounted.  Once it could also DROP, a typo unmounted
//     the packs of the map you were still playing, and SV_Map_f's "Can't find"
//     early-return never put them back.  So the drop now runs from
//     FS_AutoUnmountStale, called from SV_SpawnServer, which is only reached once
//     the load is committed.  It still runs before the world and its assets load,
//     which is the part that has to see the smaller index.
//
//   * "we mounted it, so we may drop it" is not a stable fact.  FS_Addon_Mount
//     RETURNS TRUE on its dup-skip path, so `fs_load steam:Team Fortress 2/tf`
//     on a pack fs_automount already mounted succeeds, writes the line into
//     fs_addons.txt and tells the user it will auto-remount next launch -- while
//     our stale record still said the pack was ours to throw away.  The drop pass
//     therefore re-checks fs_addons.txt at the moment it is about to unmount.
#define FS_MAPDEPS_FILE "data/mapdeps.txt"
#define FS_MAPDEPS_NET "data/mapdeps.net.txt"	//ftesurf (P1099): the menu's copy from the Pi
#define FS_MAXAUTOMOUNT 8
static char fs_automounted[FS_MAXAUTOMOUNT][MAX_OSPATH];	//ftesurf (P183): resolved syspaths this code mounted
static int fs_numautomounted;
static char fs_automountwant[FS_MAXAUTOMOUNT][MAX_OSPATH];	//ftesurf (P184): what the map now loading asked for
static int fs_numautomountwant;
// Fixed client asset requests may retain their packs for this FS session.
static double fs_knife_assets_retry;
#ifndef SERVERONLY
static double fs_css_weapon_assets_retry;
#endif
static void FS_GoldSrc_Forget(void);
static void FS_SessionMounts_Forget(void)
{
	fs_knife_assets_path[0] = 0;
	fs_knife_assets_retry = 0;
	fs_portal_pack[0][0] = fs_portal_pack[1][0] = 0;
	fs_portal_retry[0] = fs_portal_retry[1] = 0;
	Cvar_ForceSet(&fs_portal_mounts, "0");
	fs_css_weapon_assets_path[0] = 0;
#ifndef SERVERONLY
	fs_css_weapon_assets_retry = 0;
	Cvar_ForceSet(&fs_css_weapon_assets, "0");
	fs_rocket_assets_retry[0] = fs_rocket_assets_retry[1] = 0;
	Cvar_ForceSet(&fs_rocket_assets, "0");
	Cvar_ForceSet(&fs_legacy_viewmodels, "0");
	Cvar_ForceSet(&fs_knife_texture, "0");
#endif
}
static void FS_AutoMount_Forget(void)	//ftesurf (P184): forward-declared at the top of the file, called from FS_FreePaths
{
	FS_GoldSrc_Forget();	//P1656
	*fs_boxfirst = *fs_boxsecond = 0;
	fs_numautomounted = 0;
	fs_numautomountwant = 0;
	FS_SessionMounts_Forget();
}
static qboolean FS_Addon_IsMounted(const char *syspath)
{
	searchpath_t *sp;
	size_t len = strlen(syspath);
	for (sp = com_searchpaths; sp; sp = sp->next)
		if (FS_Addon_IsFamily(sp, syspath, len))
			return true;
	return false;
}
//ftesurf (Patch 480): the map browser's badge for one mapdeps.txt spec -- 0 not
//installed, 1 installed, 2 mounted now, -1 cannot tell.  QUIET: most players lack
//most games.  Only a steam: spec is checked for existence (ResolveEx answers a
//relative or absolute one without looking), so any other spec is 2 or -1.
int FS_AddonState(const char *spec)
{
	char syspath[MAX_OSPATH];
	if (!spec || !*spec || !FS_Addon_ResolveEx(spec, syspath, sizeof(syspath), true))
		return 0;
	if (FS_Addon_IsMounted(syspath))
		return 2;
	return strncmp(spec, "steam:", 6) ? -1 : 1;
}
//ftesurf (P184): has this pack been adopted into fs_addons.txt since we mounted it?
//`fs_load` can promote an automounted pack to a permanent one behind our back (its
//dup-skip returns true, so FS_Load_f saves the line and reports success), and after
//that it is the user's, not ours.  Read rather than cached: fs_load rewrites the
//file, and a cache would have to be invalidated from the very place that is the
//problem.  Only ever runs on the drop path, a few KB at most.
static qboolean FS_Addon_IsListed(const char *syspath)
{
	char *file, *line, *nl, *e;
	char resolved[MAX_OSPATH];
	qboolean found = false;

	file = FS_LoadMallocFile(FS_ADDONS_FILE, NULL);
	if (!file)
		return false;
	for (line = file; line && *line && !found; line = nl)
	{
		nl = strchr(line, '\n');
		if (nl)
			*nl++ = 0;
		while (*line == ' ' || *line == '\t' || *line == '\r')
			line++;
		for (e = line + strlen(line); e > line && (e[-1]==' '||e[-1]=='\t'||e[-1]=='\r'); )
			*--e = 0;
		if (!*line || line[0]=='#' || (line[0]=='/'&&line[1]=='/'))
			continue;
		//QUIET: an uninstalled game listed here is normal and already reported at boot.
		if (FS_Addon_ResolveEx(line, resolved, sizeof(resolved), true) && !Q_strcasecmp(resolved, syspath))
			found = true;
	}
	BZ_Free(file);
	return found;
}
/*
================================================================================
ftesurf (P186): the runtime asset cache.

WHAT IT IS FOR.  P175 mounts a map's Steam pack, P183/P184 give it back.  What
neither fixes is that a REPEAT visit pays the mount again, and the mount is a
fixed cost -- ~1.4s of directory walk and ~14MB of allocation for TF2's
147,457-entry pak01_dir.vpk -- regardless of whether the map reads six files out
of it or six thousand.  Every measured surf map reads a few hundred.  So: copy
the ones it actually reads into <gamedir>/cache, and once we can PROVE the copy
is complete, stop mounting the pack for that map at all.

WHY OBSERVE INSTEAD OF PREDICT.  The plan for this step was to re-implement
tools/mapdeps.py's dependency walk in C: texdata lumps -> .vmt -> its textures
-> static props -> .mdl/.vvd/.vtx -> cdmaterials -> skybox.  Harvesting what the
map ACTUALLY OPENED is both far less code and strictly more accurate, because it
also catches everything no static walk can predict -- a lazily-loaded model, an
asset pulled in by a cvar the player changed, the sky VMT indirection P181 added.
The hook is one `if` at the bottom of FS_FLocateFile, which every read in the
engine already funnels through.

HOW COMPLETENESS IS PROVEN, which is the only part that is subtle.  An
incomplete cache is worse than no cache: it renders the map with missing
textures, which is complaint #1 of this entire workstream.  So a map is never
trusted on the strength of one harvest.

  visit 1  pack mounted.  Every file whose top hit is INSIDE the pack is copied
           to <gamedir>/cache.  Manifest written with state 0.
  visit 2  manifest is state 0, so the pack is mounted AGAIN.  But the cache
           outranks it (see the mount in FS_ReloadPackFilesFlags), so every file
           visit 1 caught now resolves from the cache and is NOT harvested.  The
           harvest set therefore contains exactly what visit 1 MISSED.  Empty
           set => the cache is complete => state 1.
  visit 3+ state 1, so the pack is not mounted at all.

The proof costs nothing to collect: "did anything reach the pack this time" is
the natural by-product of the priority order, not an extra pass.  A map that
declares a dependency but genuinely reads nothing out of the pack reaches state
1 on visit 1, which is correct rather than a special case.

This is "slow twice, fast forever" where the plan said "slow once".  That is a
deliberate trade and it is the honest one: the alternative is trusting a single
observation, whose failure mode is silently missing textures on visit 2.

WHAT STILL INVALIDATES A MANIFEST.  The pack set for the map changing
(mapdeps.txt regenerated), and the permanent addon set changing -- fs_load,
fs_unload, a game installed or uninstalled -- because a file cached when nothing
outranked it could be outranked afterwards.  The first is compared directly; the
second is caught by a checksum of fs_addons.txt stored in the manifest.  Neither
covers a Steam game being UPDATED under us; fs_cache_clear is the answer to that
and is why an explicit purge exists.

THREADING.  FS_Cache_Note runs on loader threads.  It allocates nothing: the
name set lives in a fixed arena allocated once on the main thread, and running
out marks the harvest incomplete rather than growing.  Everything else here is
main-thread only.
================================================================================
*/
#define FS_CACHE_MANIFESTDIR	"fscache"		//inside the cache searchpath, but not a name any Source content tree uses
#define FS_CACHE_MAXFILES		24576			//largest measured per-map dependency set is ~6900 (what_is_this, 244MB)
#define FS_CACHE_ARENA			(1024*1024)		//~20k names at the observed average length
#define FS_CACHE_HASHSIZE		4096			//power of two; masked, not modulo'd
#define FS_CACHE_MAXCOPY		(192*1024*1024)	//per-file sanity cap; nothing legitimate is near this
#define FS_CACHE_SETTLE			2.0				//seconds of no new names before the drain starts
#define FS_CACHE_TICKFILES		48				//per client frame, once settled...
#define FS_CACHE_TICKBYTES		(2*1024*1024)	//...and no more than this, so the drain never shows as a hitch

static char		*fs_hv_arena;		//NUL-separated names
static size_t	 fs_hv_used;
static int		*fs_hv_ofs;			//FS_CACHE_MAXFILES offsets into the arena, in insertion order
static int		*fs_hv_chain;		//FS_CACHE_MAXFILES next-in-bucket indices, -1 terminated
static int		*fs_hv_bucket;		//FS_CACHE_HASHSIZE heads, -1 empty
static int		 fs_hv_num;			//names recorded for this map
static int		 fs_hv_done;		//names already copied out
/* ftesurf (P235): WHAT ACTUALLY HAPPENED TO EACH NAME.

The manifest used to be a list of names SEEN and a claim, computed from those names, that
the map could load from the cache alone.  It was never a claim about files, and the two
came apart: surf_sodacity's manifest promises 526 files and 62 of them are not on disk --
including materials/models/props/de_venice/venice_streetlight_1/venice_streetlight_1_lamp_off.vmt,
which exists in CS:GO, is listed at line 295, and is the single material that map reports
missing.  The manifest still said `state 1`, so fs_automount trusted it and did not mount
CS:GO, and nothing downstream could tell the difference.

The mechanism was FS_Cache_CopySome's six `continue` paths, none of which the manifest
heard about, plus FS_Cache_PrevHas skipping the name forever afterwards on the strength of
the previous visit having LISTED it.  One failed copy, permanently claimed.

So each name now carries what became of it, and the manifest is written from that. */
#define FS_HV_UNKNOWN	0	//not copied, for any of the reasons below: blocks completeness
#define FS_HV_CACHED	1	//the bytes are in <gamedir>/cache/<packkey>/<name>
#define FS_HV_ELSEWHERE	2	//served by a searchpath that is NOT one of the packs we mounted -- the map's
							//own pakfile, or the base gamedir -- so it will still be there on a cached
							//load and the cache does not need a copy.  Not listed, does not block.
static qbyte	*fs_hv_state;		//FS_CACHE_MAXFILES of the above, parallel to fs_hv_ofs
static qboolean	 fs_hv_overflow;	//ran out of arena/slots, so "nothing was missed" cannot be claimed
static qboolean	 fs_hv_armed;		//read unlocked on the hot path; only ever set with the arena allocated
static void		*fs_hv_mutex;
static float	 fs_hv_lastadd;
static char		 fs_hv_map[MAX_QPATH];		//map the current harvest belongs to
static char		 fs_hv_pending[MAX_QPATH];	//map the load in flight is for; promoted once the load commits
static char		*fs_hv_copybuf;
static size_t	 fs_hv_copysz;
static int		 fs_hv_files;		//copied this map
static qofs_t	 fs_hv_bytes;		//copied this map
static char		 fs_hv_packs[FS_MAXAUTOMOUNT][MAX_OSPATH];
static int		 fs_hv_numpacks;
static unsigned int fs_hv_sig;

//case-insensitive FNV-1a, and it must fold '\\' the same way FS_GetCleanPath does or
//the same file could occupy two slots.
static unsigned int FS_Cache_HashName(const char *s)
{
	unsigned int h = 2166136261u;
	for (; *s; s++)
	{
		unsigned char c = (unsigned char)*s;
		if (c >= 'A' && c <= 'Z')
			c += 'a'-'A';
		else if (c == '\\')
			c = '/';
		h = (h ^ c) * 16777619u;
	}
	return h;
}

//A checksum of fs_addons.txt, stored in every manifest.  That file is exactly what
//decides which permanent addons are mounted and in what order, so if it changes, a
//file we cached because nothing outranked it might now be outranked -- and every
//manifest has to be re-proven.  fs_load and fs_unload both rewrite the file, so this
//needs no cooperation from them.
static unsigned int FS_Cache_AddonSig(void)
{
	unsigned int h = 2166136261u;
	qofs_t sz = 0, i;
	qbyte *f = FS_LoadMallocFile(FS_ADDONS_FILE, &sz);
	if (f)
	{
		for (i = 0; i < sz; i++)
			h = (h ^ f[i]) * 16777619u;
		BZ_Free(f);
	}
	return h;
}

static void FS_Cache_ManifestName(const char *map, char *out, size_t outsize)
{
	Q_snprintfz(out, outsize, FS_CACHE_MANIFESTDIR "/%s.txt", map);
}

/* ftesurf (P197): one directory per pack, instead of one flat tree for all of them.

P186 wrote every harvested file to <gamedir>/cache/<name>, so TF2's and CS:GO's copies of
the same filename landed on the same path with nothing left to tell them apart and the last
writer winning.  The key below namespaces them.

It is BOTH readable and unique on purpose.  The last two components of the resolved system
path are what a person recognises ("Team Fortress 2/tf" -> team_fortress_2_tf), and eight
hex digits of FNV-1a over the whole path are what stop two installs whose tails agree
(a second Steam library, or "common/X/tf" against "backup/X/tf") sharing a directory.  A
key derived from the pack SPEC instead would not do: two different specs can resolve to one
game, which is exactly why fs_automounted[] holds resolved paths. */
static void FS_Cache_PackKey(const char *syspath, char *out, size_t outsize)
{
	size_t len = strlen(syspath);
	size_t start = 0, i, o = 0;
	int slashes = 0;
	unsigned int h;

	while (len && (syspath[len-1] == '/' || syspath[len-1] == '\\'))
		len--;						//a trailing slash is not a component
	for (i = len; i > 0; i--)
	{
		if (syspath[i-1] == '/' || syspath[i-1] == '\\')
			if (++slashes == 2)
			{
				start = i;
				break;
			}
	}

	for (i = start; i < len && o+10 < outsize; i++)
	{
		char c = syspath[i];
		if (c >= 'A' && c <= 'Z')
			c += 'a'-'A';
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')))
			c = '_';
		if (c == '_' && (!o || out[o-1] == '_'))
			continue;				//no leading or doubled underscores; these paths are noisy enough
		out[o++] = c;
	}
	while (o && out[o-1] == '_')
		o--;
	out[o] = 0;

	h = FS_Cache_HashName(syspath);	//case-folded and '\\'-folded, so one install always keys the same
	Q_snprintfz(out+o, outsize-o, "%s%08x", o?"_":"pack_", h);
}

//The absolute system path of one pack's cache directory.  FS_Addon_Mount takes an absolute
//path directly (FS_Addon_ResolveEx's arg[1]==':' arm), so this is all the mount needs.
static qboolean FS_Cache_PackDir(const char *syspath, char *out, size_t outsize)
{
	char key[MAX_QPATH];
	FS_Cache_PackKey(syspath, key, sizeof(key));
	return FS_SystemPath(key, FS_GAMECACHE, out, (int)outsize);
}

static int QDECL FS_Cache_AnyFileVisit(const char *fname, qofs_t fsize, time_t mtime, void *parm, searchpathfuncs_t *spath)
{
	*(qboolean*)parm = true;
	return false;	//one is enough
}
//Does this pack's cache directory actually hold anything?  A manifest that says "proven"
//is worthless if someone deleted the tree underneath it, and the failure mode of trusting
//it is a map rendered with missing textures -- complaint #1 of this whole workstream.
static qboolean FS_Cache_PackDirHasFiles(const char *syspath)
{
	char dir[MAX_OSPATH];
	qboolean found = false;
	if (!FS_Cache_PackDir(syspath, dir, sizeof(dir)))
		return false;
	Sys_EnumerateFiles(dir, "*", FS_Cache_AnyFileVisit, &found, NULL);
	return found;
}

//Is this automounted path one of ours rather than a real Steam game?  Answered by location
//rather than by a parallel bookkeeping array, because P184's drop pass memmoves
//fs_automounted[] and a second array would have to be kept in step with it forever.
static qboolean FS_Cache_IsOurDir(const char *syspath)
{
	char root[MAX_OSPATH];
	size_t len;
	if (!FS_SystemPath("", FS_GAMECACHE, root, sizeof(root)))
		return false;
	len = strlen(root);
	while (len && (root[len-1] == '/' || root[len-1] == '\\'))
		len--;
	return len && !Q_strncasecmp(syspath, root, len)
			&& (syspath[len] == '/' || syspath[len] == '\\' || !syspath[len]);
}

/* ftesurf (P197): the previous visit's name set, and why completeness is now a set
comparison rather than a priority trick.

P186 proved a map complete by mounting the pack again on visit 2 and observing that nothing
reached it -- which only works because the cache outranked the pack, i.e. because of the
mount placement that turns out to be wrong.  With the cache mounted in the pack's own slot
that observation is unavailable, and it should be: the proof should not depend on an
ordering the rest of the design is trying to get rid of.

So visit 1 records the names it harvested INTO the manifest, and visit 2 -- which mounts the
pack again, with no cache dir in the way -- is complete when its own set is a subset of
that.  Same guarantee, no dependence on priority, and it also tells the copy pass which
names are new, so a confirming visit re-copies nothing. */
static char	 *fs_hv_prev;		//the previous manifest's name list, NUL-separated, Z_Malloc'd
static char	**fs_hv_previdx;	//pointers into it, sorted, for bsearch
static int	  fs_hv_prevnum;

static int QDECL FS_Cache_PrevSort(const void *a, const void *b)
{
	return Q_strcasecmp(*(const char*const*)a, *(const char*const*)b);
}
static qboolean FS_Cache_PrevHas(const char *name)
{
	int lo = 0, hi = fs_hv_prevnum-1;
	while (lo <= hi)
	{
		int mid = (lo+hi)>>1;
		int c = Q_strcasecmp(name, fs_hv_previdx[mid]);
		if (!c)
			return true;
		if (c < 0)
			hi = mid-1;
		else
			lo = mid+1;
	}
	return false;
}
static void FS_Cache_PrevFree(void)
{
	Z_Free(fs_hv_prev);
	Z_Free(fs_hv_previdx);
	fs_hv_prev = NULL;
	fs_hv_previdx = NULL;
	fs_hv_prevnum = 0;
}

static void FS_Cache_ResetSet(void)
{
	int i;
	fs_hv_num = fs_hv_done = 0;
	fs_hv_used = 0;
	fs_hv_overflow = false;
	if (fs_hv_bucket)
		for (i = 0; i < FS_CACHE_HASHSIZE; i++)
			fs_hv_bucket[i] = -1;
	if (fs_hv_state)
		memset(fs_hv_state, FS_HV_UNKNOWN, FS_CACHE_MAXFILES);	//ftesurf (P235)
}

//Allocated once, on the main thread, and never grown -- FS_Cache_Note must not allocate.
static qboolean FS_Cache_Alloc(void)
{
	if (fs_hv_arena)
		return true;
	if (!fs_hv_mutex)
		return false;
	fs_hv_arena  = Z_Malloc(FS_CACHE_ARENA);
	fs_hv_ofs    = Z_Malloc(sizeof(int)*FS_CACHE_MAXFILES);
	fs_hv_chain  = Z_Malloc(sizeof(int)*FS_CACHE_MAXFILES);
	fs_hv_bucket = Z_Malloc(sizeof(int)*FS_CACHE_HASHSIZE);
	fs_hv_state  = Z_Malloc(FS_CACHE_MAXFILES);	//ftesurf (P235)
	if (!fs_hv_arena || !fs_hv_ofs || !fs_hv_chain || !fs_hv_bucket || !fs_hv_state)
		return false;
	FS_Cache_ResetSet();
	return true;
}

//The hot-path hook, called from the bottom of FS_FLocateFile, possibly on a loader thread.
static void FS_Cache_Note(const char *fname, searchpath_t *sp)
{
	unsigned int h;
	int i;
	size_t l;

	if (!fs_hv_armed || !(sp->flags & SPF_HARVEST))
		return;		//two loads and a mask for every lookup in the engine; everything else is behind them

	l = strlen(fname);
	if (!l || l >= MAX_QPATH)
		return;
	if (!Sys_LockMutex(fs_hv_mutex))
		return;

	h = FS_Cache_HashName(fname) & (FS_CACHE_HASHSIZE-1);
	for (i = fs_hv_bucket[h]; i >= 0; i = fs_hv_chain[i])
		if (!Q_strcasecmp(fs_hv_arena + fs_hv_ofs[i], fname))
			break;
	if (i < 0)
	{
		if (fs_hv_num >= FS_CACHE_MAXFILES || fs_hv_used + l + 1 > FS_CACHE_ARENA)
			fs_hv_overflow = true;	//no growth from this thread; the map just does not get to claim completeness
		else
		{
			i = fs_hv_num++;
			fs_hv_ofs[i] = (int)fs_hv_used;
			memcpy(fs_hv_arena + fs_hv_used, fname, l+1);
			fs_hv_used += l+1;
			fs_hv_chain[i] = fs_hv_bucket[h];
			fs_hv_bucket[h] = i;
			fs_hv_lastadd = (float)realtime;
		}
	}

	Sys_UnlockMutex(fs_hv_mutex);
}

//Copy up to maxfiles/maxbytes of the outstanding set into the cache.  Main thread only.
static void FS_Cache_CopySome(int maxfiles, size_t maxbytes)
{
	flocation_t loc;
	vfsfile_t *f, *w;
	const char *name;
	size_t did = 0;
	qofs_t flen;
	int pk;
	char dest[MAX_OSPATH];	//ftesurf (P235): the SYSTEM path now -- see the write below

	while (fs_hv_done < fs_hv_num && maxfiles > 0 && did < maxbytes)
	{
		int idx = fs_hv_done++;
		name = fs_hv_arena + fs_hv_ofs[idx];
		maxfiles--;

		//ftesurf (P197): a name the previous visit already filed is already on disk, so a
		//confirming visit copies NOTHING and costs no I/O at all.  It still has to be
		//counted by the caller's subset test, which is why this skip is here and not in
		//FS_Cache_Note -- the set is the proof, the copy is just the payload.
		//
		//ftesurf (P235): "already on disk" is only true because the manifest now lists what
		//was WRITTEN rather than what was seen, and FS_Cache_LoadPrev refuses to read a v2
		//one.  Under v2 this line is what turned a single failed copy into a permanent claim.
		if (FS_Cache_PrevHas(name))
		{
			fs_hv_state[idx] = FS_HV_CACHED;
			continue;
		}

		//Re-located rather than remembered: a searchpath_t* held across a map load could
		//have been freed, and re-asking is also the check we want.  If the top hit is no
		//longer inside a harvestable pack then something better provides the file now, and
		//caching it would put a redundant copy where it can only ever be shadowed.
		if (!FS_FLocateFile(name, FSLF_IFFOUND|FSLF_DONTREFERENCE, &loc) || !loc.search)
		{
			Con_DPrintf("fs_cache: %s does not resolve any more; not cached\n", name);
			continue;
		}
		if (!(loc.search->flags & SPF_HARVEST))
		{
			//Served by something that is not one of the packs we mounted -- the map's own
			//pakfile, or the base gamedir -- and both of those are still there on a cached
			//load.  Nothing to copy, and nothing that should stop the map claiming the cache.
			fs_hv_state[idx] = FS_HV_ELSEWHERE;
			continue;
		}

		//ftesurf (P197): WHICH pack served it decides which directory it is filed under.
		//Taken from the location rather than guessed, and taken here rather than in
		//FS_Cache_Note because this is where a searchpath_t is legitimately in hand.
		for (pk = 0; pk < fs_hv_numpacks; pk++)
			if (FS_Addon_IsFamily(loc.search, fs_hv_packs[pk], strlen(fs_hv_packs[pk])))
				break;
		if (pk == fs_hv_numpacks)
		{
			fs_hv_state[idx] = FS_HV_ELSEWHERE;
			continue;	//SPF_HARVEST but not one of ours any more; do not invent a home for it
		}

		f = FS_OpenReadLocation(name, &loc);
		if (!f)
		{
			Con_DPrintf("fs_cache: %s located but would not open; not cached\n", name);
			continue;
		}
		flen = VFS_GETLEN(f);	//not loc.len: FS_OpenReadLocation may have wrapped a filter around it
		if (flen > FS_CACHE_MAXCOPY)
		{
			VFS_CLOSE(f);
			Con_DPrintf("fs_cache: %s is over the %i-byte per-file cap; not cached\n", name, FS_CACHE_MAXCOPY);
			continue;
		}
		if (flen + 1 > fs_hv_copysz)
		{
			Z_Free(fs_hv_copybuf);
			fs_hv_copysz = (size_t)flen + 1;
			fs_hv_copybuf = Z_Malloc(fs_hv_copysz);
			if (!fs_hv_copybuf)
			{
				fs_hv_copysz = 0;
				VFS_CLOSE(f);
				Con_DPrintf("fs_cache: no memory for %s; not cached\n", name);
				continue;
			}
		}
		if (flen && VFS_READ(f, fs_hv_copybuf, (int)flen) != (int)flen)
		{
			VFS_CLOSE(f);
			Con_DPrintf("fs_cache: short read on %s; not cached\n", name);
			continue;	//the map stays unproven so the next visit tries again
		}
		VFS_CLOSE(f);

		/* Not FS_WriteFile, and not COM_WriteFile.

		COM_WriteFile Sys_Printf's every name and then calls FS_FlushFSHashWritten, which
		takes COM_WorkerLock and walks every searchpath.  Doing that thousands of times would
		be both a wall of console spam and a stall.  The hash does not need updating either --
		the pack is still mounted and already resolves these names to byte-identical content;
		the next rebuild picks the cache up.

		ftesurf (P235): AND FS_WriteFile CANNOT EXPRESS THIS PATH.  It goes through FS_OpenVFS,
		which cleans the name into a char[MAX_QPATH] (fs.c:3287) -- 128 bytes.  The destination
		here is the 45-character pack key plus a Source content path, and Source content paths
		run to ninety-odd characters, so the sum crosses 128 for exactly the deep ones:

		  materials/models/props/de_venice/venice_streetlight_1/venice_streetlight_1.vmt      124  written
		  materials/models/props/de_venice/.../venice_streetlight_1_lamp_off.vmt              133  REFUSED
		  materials/models/props/de_nuke/hr_nuke/chainlink_fence_001/chainlink_fence_001.vmt  128  REFUSED

		FS_GetCleanPath refuses with a THROTTLED "filename too long", so 62 of surf_sodacity's
		526 files silently never arrived -- among them the one material that map reports
		missing, which is the whole reported bug.  P197 introduced it by prefixing the pack key
		onto the relative name; the length was never anybody's decision.

		The write therefore goes to the system path directly, exactly as FS_OpenWithFriends
		does (fs.c:3232-3240): the pack DIRECTORY is short enough to survive cleaning, and the
		content name is appended to it afterwards.  Reads were never affected -- the cache
		directory is mounted as a searchpath, so the name the engine asks for is the content
		path alone. */
		if (!FS_Cache_PackDir(fs_hv_packs[pk], dest, sizeof(dest)))
		{
			Con_DPrintf("fs_cache: no cache directory for %s; %s not cached\n", fs_hv_packs[pk], name);
			continue;
		}
		FS_CleanDir(dest, sizeof(dest));
		Q_strncatz(dest, name, sizeof(dest));
		COM_CreatePath(dest);
		w = VFSOS_Open(dest, "wbp");
		if (!w)
		{
			Con_DPrintf("fs_cache: could not write %s; not cached\n", dest);
			continue;
		}
		if (VFS_WRITE(w, fs_hv_copybuf, (int)flen) != (int)flen)
		{
			VFS_CLOSE(w);
			Con_DPrintf("fs_cache: short write on %s; not cached\n", dest);
			continue;	//a half-written file in the cache is worse than none: leave it unproven
		}
		VFS_CLOSE(w);
		fs_hv_state[idx] = FS_HV_CACHED;	//ftesurf (P235): the ONLY place this is earned by a copy
		fs_hv_files++;
		fs_hv_bytes += flen;
		did += (size_t)flen;
	}
}

/* ftesurf (P197/P235): manifest v3 -- the same header, plus the FILE set the proof needs.

Sized from what can actually be written rather than guessed at.  P184's fs_addons.txt
truncation was a fixed buffer plus Q_strncatz, and it silently lost the line it was adding;
this one has a name list in it, which is 25 names for surf_utopia and ~6,900 for the worst
map in the library, so a fixed buffer would be that bug waiting to happen.  The bound is
exact: header + one "pack <path>\n" per pack + every previous name + every current name,
each with an "f " and a newline. */
static qboolean FS_Cache_WriteManifest(void)
{
	char path[MAX_QPATH];
	char *out;
	size_t outsize, used = 0;
	int i, n = 0;
	qboolean complete;

	if (!*fs_hv_map)
		return false;

	/* The completeness proof.  Visit 1 has no previous set, so a map that needed anything at
	all fails it and comes back for visit 2; a map that needed NOTHING from its pack passes
	immediately, which is right and is what P186 did too.  Visit 2 mounts the pack again with
	no cache in the way, so it sees the same names, and every one of them is already known.

	An overflowed name set can never claim it: the names dropped on the floor are exactly the
	ones we do not know about.

	ftesurf (P235): AND THE FILE HAS TO BE THERE.  The subset test above proves the dependency
	set has stopped moving; it says nothing at all about whether the bytes were written, and
	FS_Cache_CopySome has six ways to fail to write them.  surf_sodacity passed this test with
	62 of its 526 files absent.  A name is now only allowed to satisfy the proof if it was
	copied (FS_HV_CACHED) or provably does not need copying (FS_HV_ELSEWHERE).

	This is the conservative direction on purpose: the failure it prevents is a map rendered
	with missing textures, and the failure it can cause is a map mounting its real pack -- a
	slower load instead of a wrong picture. */
	complete = !fs_hv_overflow;
	for (i = 0; i < fs_hv_num && complete; i++)
	{
		//ftesurf (P235): SAY WHICH NAME STOPPED IT.  "one more visit to prove it" on visit
		//five is the same sentence as on visit one and carries none of the difference, and
		//working out which of several hundred names is holding a map back is otherwise a
		//question only a debugger can answer.
		if (fs_hv_state[i] == FS_HV_UNKNOWN)
		{
			Con_DPrintf("fs_cache: %s not proven: %s was never copied\n",
						fs_hv_map, fs_hv_arena + fs_hv_ofs[i]);
			complete = false;
		}
		else if (fs_hv_state[i] == FS_HV_CACHED && !FS_Cache_PrevHas(fs_hv_arena + fs_hv_ofs[i]))
		{
			Con_DPrintf("fs_cache: %s not proven: %s is new this visit\n",
						fs_hv_map, fs_hv_arena + fs_hv_ofs[i]);
			complete = false;	//copied for the first time this visit: the set has not settled yet
		}
	}

	//ftesurf (P235): the shape of the visit in one line, because "one more visit to prove it"
	//is the same sentence on visit one and visit five and carries none of the difference.
	{
		int st[3] = {0,0,0}, prevhas = 0;
		for (i = 0; i < fs_hv_num; i++)
		{
			if (fs_hv_state[i] < 3)
				st[fs_hv_state[i]]++;
			if (FS_Cache_PrevHas(fs_hv_arena + fs_hv_ofs[i]))
				prevhas++;
		}
		Con_DPrintf("fs_cache: %s -- %i noted (%i in the cache, %i served elsewhere, %i not copied), "
					"%i already filed, prev %i, overflow %i -> %s\n",
					fs_hv_map, fs_hv_num, st[FS_HV_CACHED], st[FS_HV_ELSEWHERE], st[FS_HV_UNKNOWN],
					prevhas, fs_hv_prevnum, fs_hv_overflow?1:0, complete?"proven":"not proven");
	}

	outsize = 256 + fs_hv_numpacks*(MAX_OSPATH+8);
	for (i = 0; i < fs_hv_prevnum; i++)
		outsize += strlen(fs_hv_previdx[i]) + 4;
	outsize += fs_hv_used + fs_hv_num*4;
	out = Z_Malloc(outsize);
	if (!out)
		return false;

	//ftesurf (P235): v3 -- every "f " line below is a file that is ON DISK in the cache, not a
	//name that was merely asked for.  The version is what makes the previous visit's list safe
	//to trust in FS_Cache_CopySome, so a v2 manifest must not be read as one: bumping it here
	//and refusing 2 in LoadPrev/MapIsComplete re-proves every map already cached, once.
	Q_snprintfz(out, outsize, "FTESURF-CACHE 3\n");
	used = strlen(out);
	for (i = 0; i < fs_hv_numpacks; i++)
	{
		Q_snprintfz(out+used, outsize-used, "pack %s\n", fs_hv_packs[i]);
		used += strlen(out+used);
	}

	//The union of what was already known and what this visit added.  Written after the pack
	//lines so a human opening one sees the identity before the inventory.
	for (i = 0; i < fs_hv_prevnum; i++, n++)
	{
		Q_snprintfz(out+used, outsize-used, "f %s\n", fs_hv_previdx[i]);
		used += strlen(out+used);
	}
	for (i = 0; i < fs_hv_num; i++)
	{
		const char *name = fs_hv_arena + fs_hv_ofs[i];
		if (FS_Cache_PrevHas(name))
			continue;
		if (fs_hv_state[i] != FS_HV_CACHED)
			continue;	//ftesurf (P235): not written, so it is not in the cache and must not be listed as if it were
		Q_snprintfz(out+used, outsize-used, "f %s\n", name);
		used += strlen(out+used);
		n++;
	}

	//"copied" is what the LAST visit had to copy, which on a confirming visit is correctly
	//zero; "files" is the size of the set.  Nothing reads either back -- they are there so the
	//manifest explains itself when you open one.  Written after the list rather than before it
	//because n is not known until the list is built, and the parser is order-free by design.
	Q_snprintfz(out+used, outsize-used, "map %s\nstate %i\nsig %u\ncopied %i\nfiles %i\n",
				fs_hv_map, complete?1:0, fs_hv_sig, fs_hv_files, n);
	used += strlen(out+used);

	FS_Cache_ManifestName(fs_hv_map, path, sizeof(path));
	FS_WriteFile(path, out, (int)used, FS_GAMECACHE);
	Z_Free(out);
	return complete;
}

//Load the previous visit's file set for `map`.  Only v3 manifests are read: a v1 (P186's, in
//the old flat tree) has neither the list nor the per-pack directories, and a v2 lists names
//that were asked for rather than files that were written.  Either is treated as absent and
//the map re-harvests from scratch.
static void FS_Cache_LoadPrev(const char *map)
{
	char path[MAX_QPATH];
	char *file, *line, *nl;
	int i, n = 0;
	size_t used = 0;

	FS_Cache_PrevFree();

	FS_Cache_ManifestName(map, path, sizeof(path));
	file = FS_MallocFile(path, FS_GAMECACHE, NULL);
	if (!file)
		return;
	//ftesurf (P235): 3, not 2.  A v2 list names files that were merely asked for, and
	//FS_Cache_CopySome trusts this list to mean "already on disk" -- which is how one failed
	//copy became a permanent claim.  Refusing it costs each already-cached map one re-harvest.
	if (strncmp(file, "FTESURF-CACHE ", 14) || atoi(file+14) != 3)
	{
		BZ_Free(file);
		return;
	}

	for (line = file; line && *line; line = nl)
	{
		nl = strchr(line, '\n');
		if (nl)
			nl++;
		if (!strncmp(line, "f ", 2))
			n++;
	}
	if (!n)
	{
		BZ_Free(file);
		return;
	}

	fs_hv_prev    = Z_Malloc(strlen(file)+1);
	fs_hv_previdx = Z_Malloc(sizeof(char*)*n);
	if (!fs_hv_prev || !fs_hv_previdx)
	{
		FS_Cache_PrevFree();
		BZ_Free(file);
		return;
	}

	for (line = file; line && *line; line = nl)
	{
		nl = strchr(line, '\n');
		if (nl)
			*nl++ = 0;
		for (i = (int)strlen(line); i > 0 && (line[i-1]=='\r'||line[i-1]==' '); )
			line[--i] = 0;
		if (strncmp(line, "f ", 2) || !line[2])
			continue;
		fs_hv_previdx[fs_hv_prevnum++] = fs_hv_prev + used;
		strcpy(fs_hv_prev + used, line+2);
		used += strlen(line+2) + 1;
	}
	BZ_Free(file);

	qsort(fs_hv_previdx, fs_hv_prevnum, sizeof(*fs_hv_previdx), FS_Cache_PrevSort);
}

//Can this map load with the cache alone?  Read at mount time, from the manifest on disk.
static qboolean FS_Cache_MapIsComplete(const char *map, char wantpath[][MAX_OSPATH], int numwant)
{
	char path[MAX_QPATH];
	char packs[FS_MAXAUTOMOUNT][MAX_OSPATH];
	char *file, *line, *nl;
	int numpacks = 0, state = 0, i, j, nresolved = 0;
	unsigned int sig = 0;
	qboolean header = false;

	FS_Cache_ManifestName(map, path, sizeof(path));
	file = FS_MallocFile(path, FS_GAMECACHE, NULL);
	if (!file)
		return false;

	for (line = file; line && *line; line = nl)
	{
		nl = strchr(line, '\n');
		if (nl)
			*nl++ = 0;
		for (i = (int)strlen(line); i > 0 && (line[i-1]=='\r'||line[i-1]==' '); )
			line[--i] = 0;

		if (!strncmp(line, "FTESURF-CACHE ", 14))
			//ftesurf (P197): a v1 manifest describes the old flat tree; re-harvest instead.
			//ftesurf (P235): and a v2 one lists names rather than files -- surf_sodacity's
			//promised 526 and delivered 464 -- so it cannot be trusted either.
			header = (atoi(line+14) == 3);
		else if (!strncmp(line, "state ", 6))
			state = atoi(line+6);
		else if (!strncmp(line, "sig ", 4))
			sig = (unsigned int)strtoul(line+4, NULL, 10);
		else if (!strncmp(line, "pack ", 5) && numpacks < FS_MAXAUTOMOUNT)
			Q_strncpyz(packs[numpacks++], line+5, sizeof(packs[0]));
	}
	BZ_Free(file);

	if (!header || state != 1)
		return false;
	if (sig != FS_Cache_AddonSig())
		return false;	//the permanent addon set moved under us; re-prove it

	//The pack set must match exactly, in both directions.  A spec that did not resolve is
	//excluded from both sides: it could not have been harvested from and cannot be mounted now.
	for (i = 0; i < numwant; i++)
	{
		if (!*wantpath[i])
			continue;
		nresolved++;
		for (j = 0; j < numpacks; j++)
			if (!Q_strcasecmp(packs[j], wantpath[i]))
				break;
		if (j == numpacks)
			return false;

		//ftesurf (P197): and the files have to still be there.  The manifest is a claim about
		//a directory, and someone can delete that directory (or copy the manifest between
		//installs) without the claim noticing.  Trusting it then renders the map with missing
		//textures, which is the exact failure this whole workstream started from, so it is
		//worth one directory probe per pack per load to refuse instead.
		if (!FS_Cache_PackDirHasFiles(wantpath[i]))
		{
			Con_DPrintf("fs_cache: %s claims %s but its cache directory is empty; re-harvesting\n", map, wantpath[i]);
			return false;
		}
	}
	if (nresolved != numpacks)
		return false;

	return true;
}

/* ftesurf (P197): mount one pack's cache directory INSTEAD of the pack, in the pack's slot.

This is the whole of the ordering fix.  Every addon searchpath is appended at the tail in
call order (FS_AddPathHandle's SPF_ADDON arm), so calling this from exactly where
FS_AutoMountForMap would have called FS_Addon_Mount puts the cached copies at exactly the
depth the pack would have had.  Nothing above them moves, nothing below them moves, and the
cache can no longer outrank the fs_addons.txt games -- not because a second rule says so,
but because there is no longer anywhere else for it to go.

FS_Addon_Mount takes an absolute path, dedups on logicalpath, and the caller records the
result in fs_automounted[] just as it does for a real pack, so P183's drop pass unmounts
these again when a later map does not want them.  No new searchpath plumbing at all. */
static qboolean FS_Cache_MountFor(const char *syspath, char *dirout, size_t dirsize)
{
	if (!FS_Cache_PackDir(syspath, dirout, dirsize))
		return false;
	return FS_Addon_Mount(dirout, ~0u);
}

//Called once the incoming map is committed, from FS_AutoUnmountStale, AFTER the drop pass
//so the harvestable set is final.  Recomputes SPF_HARVEST from scratch every map: the flag
//is on searchpaths, and which searchpaths are ours changes on every load.
static void FS_Cache_BeginMap(void)
{
	searchpath_t *sp;
	size_t len;
	int i;

	for (sp = com_searchpaths; sp; sp = sp->next)
		sp->flags &= ~SPF_HARVEST;

	fs_hv_armed = false;
	Q_strncpyz(fs_hv_map, fs_hv_pending, sizeof(fs_hv_map));
	fs_hv_files = 0;
	fs_hv_bytes = 0;
	fs_hv_numpacks = 0;
	FS_Cache_ResetSet();
	FS_Cache_PrevFree();

	if (!fs_assetcache.ival || !*fs_hv_map || !fs_numautomounted)
		return;		//nothing of ours is mounted, so there is nothing this map could need cached
	if (!FS_Cache_Alloc())
		return;

	for (i = 0; i < fs_numautomounted; i++)
	{
		//ftesurf (P197): fs_automounted[] now holds cache directories as well as packs, since
		//a cached load mounts one in the pack's place and P183's drop pass has to be able to
		//take it away again.  Harvesting out of one would copy the cache onto itself and, worse,
		//would let a confirming visit "prove" a map against its own output.  A cached load has
		//nothing to harvest, and if NOTHING real is mounted the harvest does not arm at all.
		if (FS_Cache_IsOurDir(fs_automounted[i]))
			continue;
		len = strlen(fs_automounted[i]);
		for (sp = com_searchpaths; sp; sp = sp->next)
			if (FS_Addon_IsFamily(sp, fs_automounted[i], len))
				sp->flags |= SPF_HARVEST;	//the gamedir, its sub-packages, its _downloads and _hd siblings
		if (fs_hv_numpacks < FS_MAXAUTOMOUNT)
			Q_strncpyz(fs_hv_packs[fs_hv_numpacks++], fs_automounted[i], sizeof(fs_hv_packs[0]));
	}
	if (!fs_hv_numpacks)
		return;

	//ftesurf (P197): what the last visit filed, so this one knows what is new and can decide
	//whether it learned anything.  See FS_Cache_WriteManifest for why that is the proof.
	FS_Cache_LoadPrev(fs_hv_map);

	fs_hv_sig = FS_Cache_AddonSig();
	fs_hv_armed = true;
}

//Called at the top of FS_AutoMountForMap, i.e. at the START of the next load, while the pack
//the harvest was reading from is still mounted.  That is the last moment the copy can be made,
//and it is also before anything of the NEW map has been touched, so the set cannot be polluted
//by the incoming map's BSP.
static void FS_Cache_EndMap(void)
{
	qboolean complete;
	if (!fs_hv_armed)
		return;
	FS_Cache_CopySome(0x7fffffff, (size_t)-1);
	complete = FS_Cache_WriteManifest();
	//ftesurf (P197): say which of the two states it reached, because "0 files" on a confirming
	//visit is the SUCCESS case and read as a failure otherwise -- nothing was copied precisely
	//because nothing new was seen, which is the proof.
	if (fs_hv_files || fs_hv_num)
	{
		char sz[64];
		Con_Printf("fs_cache: %s, %i file%s (%s), %i name%s known -- %s\n",
					fs_hv_map, fs_hv_files, fs_hv_files==1?"":"s",
					FS_AbbreviateSize(sz, sizeof(sz), fs_hv_bytes),
					fs_hv_num, fs_hv_num==1?"":"s",
					fs_hv_overflow?"set overflowed, will re-harvest":
					complete?"proven, next visit mounts the cache":"one more visit to prove it");
	}
	else
		Con_DPrintf("fs_cache: %s needed nothing from its pack; marked complete\n", fs_hv_map);
	fs_hv_armed = false;
}

//Drain a little at a time, from the client frame, once the set has stopped growing.  This is
//what makes "play one map, then quit" still populate the cache -- the map-change drain alone
//would never run for that player.
void FS_Cache_Tick(void)
{
	if (!fs_hv_armed || fs_hv_done >= fs_hv_num)
		return;
	if (realtime - fs_hv_lastadd < FS_CACHE_SETTLE)
		return;
	FS_Cache_CopySome(FS_CACHE_TICKFILES, FS_CACHE_TICKBYTES);
	if (fs_hv_done >= fs_hv_num)
		FS_Cache_WriteManifest();	//so a quit here is not wasted; rewritten with final numbers at map end
}

//The searchpaths this harvest was reading from are about to be freed (fs_restart, shutdown).
//Whatever has not been copied yet cannot be, so drop the set rather than let the next map
//write a manifest claiming it.
static void FS_Cache_Forget(void)
{
	fs_hv_armed = false;
	FS_Cache_ResetSet();
	FS_Cache_PrevFree();
	*fs_hv_map = 0;
	*fs_hv_pending = 0;
	fs_hv_numpacks = 0;
}

/* ftesurf (P197): the cache is no longer a mounted searchpath, so the two commands open a
throwaway handle over its directory, use it, and close it again.  That is the Patch 26
FS_IndexArchive_Visit pattern -- FS_OpenPackByExtension/VFSOS_OpenPath hand back a
searchpathfuncs_t without touching com_searchpaths -- and it is strictly better here: these
commands now work on the whole cache regardless of which packs happen to be mounted, which
under the old FindPath they did not.  VFSOS_OpenPath tolerates a directory that does not
exist yet, so a first run reports an empty cache rather than an error. */
static searchpathfuncs_t *FS_Cache_OpenRoot(char *rootout, size_t rootsize)
{
	size_t len;
	if (!FS_SystemPath("", FS_GAMECACHE, rootout, (int)rootsize))
		return NULL;
	//FS_NativePath's empty-name form ends in '/'; every other caller of VFSOS_OpenPath in this
	//file passes a bare directory, so match them rather than find out the hard way.
	len = strlen(rootout);
	while (len && (rootout[len-1] == '/' || rootout[len-1] == '\\'))
		rootout[--len] = 0;
	return VFSOS_OpenPath(NULL, NULL, rootout, rootout, "");
}

struct fscachesize_s { int files; qofs_t bytes; };
static int QDECL FS_Cache_SizeVisit(const char *fname, qofs_t fsize, time_t mtime, void *parm, searchpathfuncs_t *spath)
{
	struct fscachesize_s *ctx = parm;
	if (*fname && fname[strlen(fname)-1] == '/')
	{	//same recursion shape as FS_RemoveTreeCallback
		char sub[MAX_OSPATH];
		Q_snprintfz(sub, sizeof(sub), "%s*", fname);
		spath->EnumerateFiles(spath, sub, FS_Cache_SizeVisit, parm);
		return true;
	}
	ctx->files++;
	ctx->bytes += fsize;
	return true;
}

static void FS_Cache_Info_f(void)
{
	struct fscachesize_s ctx = {0, 0};
	char root[MAX_OSPATH];
	char sz[64];
	searchpathfuncs_t *h = FS_Cache_OpenRoot(root, sizeof(root));
	if (!h)
	{
		Con_Printf("fs_cache_info: no cache directory\n");
		return;
	}
	h->EnumerateFiles(h, "*", FS_Cache_SizeVisit, &ctx);
	h->ClosePath(h);
	Con_Printf("%s: %i files, %s\n", root, ctx.files, FS_AbbreviateSize(sz, sizeof(sz), ctx.bytes));
	Con_Printf("fs_assetcache is %s.\n", fs_assetcache.ival?"on":"off");
}

static void FS_Cache_Clear_f(void)
{
	char root[MAX_OSPATH];
	searchpathfuncs_t *h;

	if (FS_RefuseInsecure())
		return;

	/* With a map name, forget just that map instead of purging everything.

	This is the answer to the one failure this design cannot detect on its own: a map is
	proven complete by a confirming visit that found nothing new, and if something is
	nevertheless loaded later still -- later than any visit has ever reached -- the cache is
	silently short and the map renders without it.  Deleting the manifest alone is enough:
	the files already harvested stay, so the re-proof costs one mount rather than a full
	re-download of 6MB of textures from the pack. */
	if (Cmd_Argc() > 1)
	{
		char path[MAX_QPATH], want[MAX_QPATH];
		COM_StripExtension(COM_SkipPath(Cmd_Argv(1)), want, sizeof(want));
		if (!*want)
			return;
		if (!Q_strcasecmp(want, fs_hv_map))
			FS_Cache_Forget();	//it is the map we are on; do not let the in-flight harvest write it back
		FS_Cache_ManifestName(want, path, sizeof(path));
		if (FS_Remove(path, FS_GAMECACHE))
			Con_Printf("fs_cache_clear: %s will re-harvest on its next two visits\n", want);
		else
			Con_Printf("fs_cache_clear: %s was not cached\n", want);
		return;
	}
	//Abandon the in-flight harvest first: it is mid-way through writing into the very tree we
	//are about to empty, and its manifest would outlive the files it describes.
	FS_Cache_Forget();
	h = FS_Cache_OpenRoot(root, sizeof(root));
	if (!h)
	{
		Con_Printf("fs_cache_clear: no cache directory\n");
		return;
	}
	//FS_RemoveTreeCallback recurses into subdirectories itself and calls FS_RebuildFSHash_Update
	//per file, which is what makes the hash forget them.  Slow per file, but a purge is explicit
	//and rare.
	h->EnumerateFiles(h, "*", FS_RemoveTreeCallback, NULL);
	h->ClosePath(h);
	Con_Printf("fs_cache_clear: emptied %s\n", root);
}

//ftesurf (P184): the drop pass, run from SV_SpawnServer once the map is committed.
//ftesurf (P186): and the point at which the asset-cache harvest is armed, because this is the
//first moment the set of packs that are ours is final AND the map is known to exist.
//FTESurf Patch 1656: a GoldSrc map's mounts (its package, and the Half-Life folders this code mounted) last only as
//long as that map: fs_gswant says whether the map now loading is one, fs_gsours what was raised for the last one.
static qboolean fs_gsactive, fs_gswant;
static char fs_gsours[FS_MAXAUTOMOUNT][MAX_OSPATH];	//every GoldSrc mount this code made and has not dropped
static int fs_numgsours;
static void FS_GoldSrc_Forget(void)
{
	fs_gsactive = fs_gswant = false;
	fs_numgsours = 0;
}
static void FS_GoldSrc_AfterDrop(void)
{	//fs_autounmount 0 keeps other packs, never these: a map that does not want one must not see GoldSrc files
	int i, j, k;
	for (i = 0; i < fs_numgsours; )
	{
		for (k = 0; k < fs_numautomountwant; k++)
			if (!Q_strcasecmp(fs_automountwant[k], fs_gsours[i]))
				break;
		if (k < fs_numautomountwant)
		{
			i++;
			continue;
		}
		for (j = 0; j < fs_numautomounted; j++)
			if (!Q_strcasecmp(fs_automounted[j], fs_gsours[i]))
			{
				FS_Addon_Unmount(fs_automounted[j]);
				memmove(fs_automounted[j], fs_automounted[j+1], (fs_numautomounted-j-1)*sizeof(fs_automounted[0]));
				fs_numautomounted--;
				break;
			}
		memmove(fs_gsours[i], fs_gsours[i+1], (fs_numgsours-i-1)*sizeof(fs_gsours[0]));
		fs_numgsours--;
	}
	fs_gsactive = fs_gswant;
}
void FS_AutoUnmountStale(void)
{
	int i, j;

	if (!fs_automount.ival || !fs_autounmount.ival)
	{
		FS_GoldSrc_AfterDrop();	//P1656
		FS_Cache_BeginMap();	//ftesurf (P186): still arm the harvest -- it does not depend on the drop
		return;
	}

	for (i = 0; i < fs_numautomounted; )
	{
		for (j = 0; j < fs_numautomountwant; j++)
			if (!Q_strcasecmp(fs_automounted[i], fs_automountwant[j]))
				break;
		if (j < fs_numautomountwant)
		{
			i++;	//the incoming map wants it too -- keep it, and skip the remount entirely
			continue;
		}

		if (!Q_strcasecmp(fs_automounted[i], fs_knife_assets_path) ||
			!Q_strcasecmp(fs_automounted[i], fs_css_weapon_assets_path) ||
			FS_Addon_IsListed(fs_automounted[i]))
		{	//Requested viewmodel assets or a listed pack belong to the session now.
			Con_DPrintf("fs_automount: \"%s\" is retained by this session, leaving it mounted\n", fs_automounted[i]);
			memmove(fs_automounted[i], fs_automounted[i+1], (fs_numautomounted-i-1)*sizeof(fs_automounted[0]));
			fs_numautomounted--;
			continue;
		}

		//Said out loud for the same reason the mount is: this takes a moment and a
		//silent stall mid-load looks like a hang.
		Con_Printf("fs_automount: dropping \"%s\", this map does not need it\n", fs_automounted[i]);
		FS_Addon_Unmount(fs_automounted[i]);
		memmove(fs_automounted[i], fs_automounted[i+1], (fs_numautomounted-i-1)*sizeof(fs_automounted[0]));
		fs_numautomounted--;
	}

	//ftesurf (P186): last, so SPF_HARVEST is computed from the set that survived the drop.
	FS_GoldSrc_AfterDrop();	//P1656: nothing of a GoldSrc map is left in the set the harvest reads
	FS_Cache_BeginMap();
}
//ftesurf (P1102): a data/map* table, read only from the gamedir's own loose files -- FS_GAMEONLY
//tries the home dir, then the install's -- never a package, downloads/ or a server's pure path,
//any of which a server can make hold one.
vfsfile_t *FS_OpenTableVFS(const char *name, qboolean unmapped)
{
	return FS_OpenVFS(name, unmapped ? "rbn" : "rb", FS_GAMEONLY);
}
static char *FS_LoadTable(const char *name)
{
	vfsfile_t *f = FS_OpenTableVFS(name, false);
	qofs_t len;
	char *buf = NULL;
	if (!f)
		return NULL;
	len = VFS_GETLEN(f);
	if (len < 4*1024*1024)
	{
		buf = BZ_Malloc(len + 1);
		if (VFS_READ(f, buf, len) == (int)len)
			buf[len] = 0;
		else
		{
			BZ_Free(buf);
			buf = NULL;
		}
	}
	VFS_CLOSE(f);
	return buf;
}
//ftesurf (P1099): a mapdeps file's "# stamp YYYYMMDDHHMMSS" (UTC) from its first lines,
//or "" when it has none -- which sorts before every stamp.  One dated after tomorrow (UTC)
//is none too, as the menu's Mmm_Stamp reads it, so no copy outranks every later table.
static void FS_MapDepsStamp(const char *file, char out[15])
{
	int n, i;
	char cap[15];
	time_t t = time(NULL) + 86400;
	struct tm *tm = gmtime(&t);	//main thread only
	out[0] = 0;
	for (n = 0; file && *file && n < 40; n++)
	{
		if (*file == '\n' || (file[0] == '\r' && file[1] == '\n'))
			break;	//P1102: a blank line ends the search, as fgets ends the menu's Mmm_Stamp
		if (!strncmp(file, "# stamp ", 8))
		{
			for (i = 0; i < 14 && file[8+i] >= '0' && file[8+i] <= '9'; i++)
				out[i] = file[8+i];
			out[i == 14 ? 14 : 0] = 0;
			if (!tm || !strftime(cap, sizeof(cap), "%Y%m%d235959", tm) || strcmp(out, cap) > 0)
				out[0] = 0;
			//P1102: the fields the menu's Mmm_Stamp also checks, so badges and mounts agree
#define D2(o) ((out[o]-'0')*10 + (out[(o)+1]-'0'))
			if (out[0] && (D2(4) < 1 || D2(4) > 12 || D2(6) < 1 || D2(6) > 31 || D2(8) > 23 || D2(10) > 59 || D2(12) > 59))
				out[0] = 0;
#undef D2
			return;
		}
		file = strchr(file, '\n');
		if (file)
			file++;
	}
}
//ftesurf (P1099): the mounts either table may name -- tools/mapdeps.py's ADDONS, as the
//menu's Mmm_KnownMount takes them, and the Momentum stand-in 0.1.32's table still names.
//Any other spec mounts any directory, and CSQC reached the shipped table too (review 2).
//P1188: Momentum's platform/ holds loose fallback/default_* materials two maps name.
static qboolean FS_MapDepsNetSpec(const char *spec)
{
	static const char *const known[] = {"steam:Team Fortress 2/tf", "steam:Counter-Strike Global Offensive/csgo",
		"steam:Portal 2/portal2", "steam:Portal/portal", "steam:Momentum Mod Playtest/mount",
		"steam:Momentum Mod Playtest/platform"};
	size_t i;
	for (i = 0; i < countof(known); i++)
		if (!strcmp(spec, known[i]))
			return true;
	return false;
}
#ifdef HAVE_CLIENT
//FTESurf Patch 1453: "mount <game>" on the loading screen for a per-map mount (FS_MapDepsNetSpec's games).
static void FS_AutoMountStep(const char *spec, qboolean cached)
{
	char step[64];
	const char *g = "content";
	if (strstr(spec, "/goldsrc/"))	//P1656
		g = "map package";
	else if (strstr(spec, "Half-Life/"))
		g = "Half-Life";
	else if (strstr(spec, "/csgo"))
		g = "CS:GO";
	else if (strstr(spec, "/tf"))
		g = "TF2";
	else if (strstr(spec, "/portal2"))
		g = "Portal 2";
	else if (strstr(spec, "/portal"))
		g = "Portal";
	else if (strstr(spec, "Momentum"))
		g = "Momentum";
	Q_snprintfz(step, sizeof(step), cached ? "mount %s cached" : "mount %s", g);
	SCR_SetLoadingFileNow(step);
}
#endif
/*FTESurf Patch 1656: GoldSrc map packages.
<gamedir>/downloads/goldsrc/<map>.pk3 holds one BSP-30 map and the files only it needs (tools/gsrcpack.py). It is
mounted, with the Half-Life game folders it names, only while that map is loaded, so a Source map never sees a
GoldSrc file. The menu fetches the catalogue (id, sizes, sha256, games) to data/goldsrc.net.txt.*/
#define FS_GOLDSRC_NET "data/goldsrc.net.txt"
static qboolean FS_GoldSrc_Id(const char *name, char *id, size_t idsize)
{
	size_t i, l = name ? strlen(name) : 0;
	if (!l || l > 60 || l >= idsize)
		return false;
	for (i = 0; i < l; i++)
	{
		char c = name[i];
		if (c >= 'A' && c <= 'Z')
			c += 'a' - 'A';
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
			return false;
		id[i] = c;
	}
	id[l] = 0;
	return l > 3 && !strcmp(id + l - 3, "_gs");	//tools/gsrcpack.py's suffix: a catalogue can never name a Source map
}
static qboolean FS_GoldSrc_Hex64(const char *h)
{
	int i;
	for (i = 0; i < 64; i++)
		if (!((h[i] >= '0' && h[i] <= '9') || (h[i] >= 'a' && h[i] <= 'f')))
			return false;
	return !h[64];
}
//The catalogue's row for a map; false when the map is not listed (see tools/gsrcpack.py for the columns).
qboolean FS_GoldSrc_Row(const char *name, goldsrcrow_t *row)
{
	char id[64], rid[64], rkind[16], rsha[72], rxzsha[72];
	unsigned long rxz, rpk3;
	char *file, *line, *nl;
	int rneeds, rflags;
	qboolean found = false;

	if (!FS_GoldSrc_Id(name, id, sizeof(id)))
		return false;
	file = FS_LoadTable(FS_GOLDSRC_NET);
	if (!file)
		return false;
	if (!strncmp(file, "FTESURF-GOLDSRC 1", 17) && (file[17] == '\n' || file[17] == '\r'))
	for (line = file; line && *line && !found; line = nl)
	{
		nl = strchr(line, '\n');
		if (nl)
			*nl++ = 0;
		if (nl && nl - line >= 2 && nl[-2] == '\r')
			nl[-2] = 0;
		if (strncmp(line, "gs ", 3) || sscanf(line, "gs %63s %15s %lu %lu %71s %d %d %71s",
				rid, rkind, &rxz, &rpk3, rsha, &rneeds, &rflags, rxzsha) != 8)
			continue;
		if (strcmp(rid, id) || !FS_GoldSrc_Hex64(rsha) || !FS_GoldSrc_Hex64(rxzsha) || rneeds < 0 || rneeds > 7)
			continue;
		found = true;
		if (row)
		{
			Q_strncpyz(row->sha, rsha, sizeof(row->sha));
			Q_strncpyz(row->xzsha, rxzsha, sizeof(row->xzsha));
			row->pk3bytes = rpk3;
			row->xzbytes = rxz;
			row->needs = rneeds;
		}
	}
	BZ_Free(file);
	return found;
}
//Where a map's package is kept; `have` says whether it is there now.
qboolean FS_GoldSrc_Package(const char *name, char *syspath, size_t syssize, qboolean *have)
{
	char id[64], path[MAX_OSPATH];
	vfsfile_t *f;
	if (!FS_GoldSrc_Id(name, id, sizeof(id)))
		return false;
	if (!syspath)
	{
		syspath = path;
		syssize = sizeof(path);
	}
	if (!FS_SystemPath(va("goldsrc/%s.pk3", id), FS_GAMEDOWNLOADS, syspath, syssize))
		return false;
	if (have)
	{
		f = VFSOS_Open(syspath, "rb");
		*have = !!f;
		if (f)
			VFS_CLOSE(f);
	}
	return true;
}
static qboolean fs_gsverify_reset;	//set when a package is written (FS_GoldSrc_Reverify)
//Is the package at syspath the catalogue's bytes? Hashed once per session per (path, size, sha).
static qboolean FS_GoldSrc_Verified(const char *syspath, const goldsrcrow_t *row)
{
	static struct {char path[MAX_OSPATH]; char sha[65]; qofs_t size; qboolean ok;} seen[16];
	static int next;
	qbyte buf[16384], digest[DIGEST_MAXSIZE];
	char got[72];
	vfsfile_t *f;
	qofs_t size;
	void *ctx;
	int i, n;

	if (fs_gsverify_reset)
	{
		memset(seen, 0, sizeof(seen));
		fs_gsverify_reset = false;
	}
	f = VFSOS_Open(syspath, "rb");
	if (!f)
		return false;
	size = VFS_GETLEN(f);
	for (i = 0; i < countof(seen); i++)
		if (seen[i].size == size && !strcmp(seen[i].sha, row->sha) && !strcmp(seen[i].path, syspath))
		{
			VFS_CLOSE(f);
			return seen[i].ok;
		}
	if (size != row->pk3bytes)
	{
		VFS_CLOSE(f);
		return false;
	}
	ctx = alloca(hash_sha2_256.contextsize);
	hash_sha2_256.init(ctx);
	while ((n = VFS_READ(f, buf, sizeof(buf))) > 0)
		hash_sha2_256.process(ctx, buf, n);
	VFS_CLOSE(f);
	hash_sha2_256.terminate(digest, ctx);
	got[Base16_EncodeBlock((const char*)digest, hash_sha2_256.digestsize, (qbyte*)got, sizeof(got)-1)] = 0;
	i = next++ % countof(seen);
	Q_strncpyz(seen[i].path, syspath, sizeof(seen[i].path));
	Q_strncpyz(seen[i].sha, row->sha, sizeof(seen[i].sha));
	seen[i].size = size;
	seen[i].ok = !Q_strcasecmp(got, row->sha);
	return seen[i].ok;
}
qboolean FS_GoldSrc_Involved(const char *map)
{
	char id[MAX_QPATH];
	qboolean have;
	COM_StripExtension(COM_SkipPath(map), id, sizeof(id));	//callers pass maps/<id>.bsp
	return fs_gsactive || (FS_GoldSrc_Package(id, NULL, 0, &have) && have);
}
//N4/N3: installed means present AND the catalogue's bytes; a fresh download resets the verdicts
void FS_GoldSrc_Reverify(void)
{
	fs_gsverify_reset = true;
}
qboolean FS_GoldSrc_Ready(const char *name)
{
	char path[MAX_OSPATH];
	goldsrcrow_t row;
	qboolean have;
	return FS_GoldSrc_Package(name, path, sizeof(path), &have) && have && FS_GoldSrc_Row(name, &row) &&
		   FS_GoldSrc_Verified(path, &row);
}
// Local imports have their own on-disk index and never satisfy the network catalogue.
static const char *const fs_gsgames[] = {"steam:Half-Life/cstrike", "steam:Half-Life/czero", "steam:Half-Life/valve"};
static qboolean FS_GoldSrc_LocalPackage(const char *name, char *path, size_t pathsize, goldsrcrow_t *row)
{
	char id[64], rid[64], display[64], kind[16], sha[65], extra, line[256];
	unsigned long bytes;
	int needs, flags, lines;
	qboolean found = false;
	vfsfile_t *f;

	if (!FS_GoldSrc_Id(name, id, sizeof(id)) || strncmp(id, "localgs_", 8))
		return false;
	f = FS_OpenVFS(FS_GOLDSRC_LOCAL_INDEX, "rb", FS_GAMEDOWNLOADS);
	if (!f)
		return false;
	if (VFS_GETLEN(f) <= 1024*1024 && VFS_GETS(f, line, sizeof(line)) &&
		!strcmp(line, "FTESURF-GOLDSRC-LOCAL 1"))
	{
		for (lines = 0; lines < 4096 && VFS_GETS(f, line, sizeof(line)); lines++)
		{
			if (sscanf(line, "local %63s %63s %15s %lu %64s %d %d %c",
				rid, display, kind, &bytes, sha, &needs, &flags, &extra) != 7 ||
				strcmp(rid, id) || strlen(sha) != 64 || !FS_GoldSrc_Hex64(sha) ||
				!bytes || bytes > 1024ul*1024*1024 || needs < 0 || needs > 7)
				continue;
			memset(row, 0, sizeof(*row));
			Q_strncpyz(row->sha, sha, sizeof(row->sha));
			row->pk3bytes = bytes;
			row->needs = needs;
			found = FS_SystemPath(va("goldsrc/imported/%s.pk3", id), FS_GAMEDOWNLOADS, path, pathsize);
			break;
		}
	}
	VFS_CLOSE(f);
	return found;
}
qboolean FS_GoldSrc_LocalReady(const char *name)
{
	char path[MAX_OSPATH];
	goldsrcrow_t row;
	return FS_GoldSrc_LocalPackage(name, path, sizeof(path), &row) && FS_GoldSrc_Verified(path, &row);
}

#ifdef FS_LOCAL_GOLDSRC_IMPORT
// Both helpers travel in the existing signed scripts/ namespace. Verify the actual
// bytes before compiling either file, never import a helper via the game's search path.
static char fs_gsimport_mainpin[] = "GSIMPORT_MAIN:4c3feb054a9d0f2a932b1241c67c2f84f93be6d758847c7098540813c39462cc";
static char fs_gsimport_packpin[] = "GSIMPORT_PACK:9cc9477ecfa404595d0cd1661291a9cb9bec23c96eb515c3c54781bdeccc2919";
static char fs_gsimport_boot[] =
	"import hashlib, os, pathlib, stat, sys, types\n"
	"def verified(path, pin):\n"
	"    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)\n"
	"    with os.fdopen(fd, 'rb') as src:\n"
	"        if not stat.S_ISREG(os.fstat(fd).st_mode):\n"
	"            sys.exit('GoldSrc: importer files must be regular files')\n"
	"        code = src.read(131073)\n"
	"    if len(code) > 131072 or hashlib.sha256(code).hexdigest() != pin.split(':', 1)[1]:\n"
	"        sys.exit('GoldSrc: importer does not match this engine; update or repair the install')\n"
	"    return compile(code, str(path), 'exec')\n"
	"root = pathlib.Path(sys.argv[1])\n"
	"path = root / 'gsrcimport.py'\n"
	"main = verified(path, sys.argv[2])\n"
	"pack = types.ModuleType('gsrcpack')\n"
	"pack.__file__ = str(root / 'gsrcpack.py')\n"
	"sys.modules[pack.__name__] = pack\n"
	"exec(verified(pack.__file__, sys.argv[3]), pack.__dict__)\n"
	"sys.argv = [str(path), *sys.argv[4:]]\n"
	"exec(main, {'__name__': '__main__', '__file__': str(path)})\n";
#endif

// Menu-only launcher. No archive name or console text becomes a command or a script path.
int FS_GoldSrc_Import(qboolean start)
{
#ifdef FS_LOCAL_GOLDSRC_IMPORT
	// sys_linux's SIGCHLD handler reaps children; receive the result over a pipe.
	static int job = -1, result;
	static const char *const options[] = {"--stock-cstrike", "--stock-czero", "--stock-valve"};
	static char python[] = "/usr/bin/python3", isolated[] = "-I", command[] = "-c";
	char scripts[MAX_OSPATH], root[MAX_OSPATH], stock[countof(options)][MAX_OSPATH], fdarg[24], status;
	char *argv[13 + 2*countof(options)];
	int i, argc, inputparam, fds[2], error;
	ssize_t got;
	pid_t pid;
	posix_spawn_file_actions_t actions;
	extern char **environ;

	if (job >= 0)
	{
		got = read(job, &status, 1);
		if (got < 0 && (errno == EAGAIN || errno == EINTR))
			return 1;
		close(job);
		job = -1;
		result = got == 1 && status == '1' ? 2 : -2;
		FS_GoldSrc_Reverify();
		Con_Printf("GoldSrc import: %s\n", result == 2 ? "scan finished" : "scan failed (see importer output)");
	}
	if (!start)
		return result;
	if ((strcmp(gamedirfile, "ftesurf") && strcmp(gamedirfile, "worldofsurf")) ||
		!FS_SystemPath(va("%s/scripts/goldsrc", gamedirfile), FS_ROOT, scripts, sizeof(scripts)) ||
		!FS_SystemPath("goldsrc", FS_GAMEDOWNLOADS, root, sizeof(root)))
	{
		Con_Printf("GoldSrc import is only available in the World of Surf gamedir.\n");
		return result = -3;
	}
	argc = 0;
	argv[argc++] = python;
	argv[argc++] = isolated;
	argv[argc++] = command;
	argv[argc++] = fs_gsimport_boot;
	argv[argc++] = scripts;
	argv[argc++] = fs_gsimport_mainpin;
	argv[argc++] = fs_gsimport_packpin;
	argv[argc++] = root;
	// An isolated preview may read the user's inputs without writing into that install.
	inputparam = COM_CheckParm("-goldsrcimportinput");
	if (inputparam && inputparam + 1 < com_argc && com_argv[inputparam + 1][0] == '/')
	{
		argv[argc++] = "--inputs";
		argv[argc++] = (char *)com_argv[inputparam + 1];
	}
	for (i = 0; i < countof(options); i++)
		if (FS_Addon_ResolveEx(fs_gsgames[i], stock[i], sizeof(stock[i]), true))
		{
			argv[argc++] = (char *)options[i];
			argv[argc++] = stock[i];
		}
	if (pipe(fds) != 0)
		return result = -2;
	if (fcntl(fds[0], F_SETFL, O_NONBLOCK) < 0 || fcntl(fds[0], F_SETFD, FD_CLOEXEC) < 0 ||
		fcntl(fds[1], F_SETFD, FD_CLOEXEC) < 0)
	{
		close(fds[0]); close(fds[1]);
		return result = -2;
	}
	Q_snprintfz(fdarg, sizeof(fdarg), "%d", fds[1]);
	argv[argc++] = "--status-fd";
	argv[argc++] = fdarg;
	argv[argc] = NULL;
	error = posix_spawn_file_actions_init(&actions);
	if (!error)
	{
		// dup2(fd, fd) as a spawn action keeps this descriptor open across exec.
		error = posix_spawn_file_actions_adddup2(&actions, fds[1], fds[1]);
		if (!error)
			error = posix_spawn(&pid, python, &actions, NULL, argv, environ);
		posix_spawn_file_actions_destroy(&actions);
	}
	close(fds[1]);
	if (error)
	{
		close(fds[0]);
		Con_Printf("GoldSrc import could not start %s: %s\n", python, strerror(error));
		return result = -2;
	}
	job = fds[0];
	Con_Printf("GoldSrc import: scanning %s\n", root);
	return result = 1;
#else
	(void)start;
	return -1;
#endif
}

//The mounts a GoldSrc map wants, most specific first; 0 when the map has no package here.
static int FS_GoldSrc_Wants(const char *map, char specs[][MAX_OSPATH], qboolean local)
{
	static const int bits[] = {2, 4, 1};
	char path[MAX_OSPATH];
	goldsrcrow_t row;
	qboolean have, listed;
	int needs = 0, n = 0, i;

	if (local)
	{
		if (!FS_GoldSrc_LocalPackage(map, specs[0], sizeof(specs[0]), &row) || !FS_GoldSrc_Verified(specs[0], &row))
			return 0;
	}
	else
	{
		if (!FS_GoldSrc_Package(map, specs[0], sizeof(specs[0]), &have) || !have)
			return 0;
		listed = FS_GoldSrc_Row(map, &row);
		if (!listed || !FS_GoldSrc_Verified(specs[0], &row))
		{	//only the catalogue's bytes mount; a stale or foreign file is left alone (the menu offers the download again)
			Con_Printf(CON_WARNING"goldsrc/%s: %s, not mounted\n", COM_SkipPath(specs[0]),
				       listed ? "not the catalogue's package" : "not in the GoldSrc catalogue");
			return 0;
		}
	}
	n = 1;
	needs = row.needs;
	for (i = 0; i < countof(fs_gsgames); i++)
	{	//A game the row names is wanted even when absent, so the miss is reported. Half-Life itself is also
		//taken whenever installed: door, button and breakable sounds are named by number, not in the catalogue.
		if (!(needs & bits[i]))
		{
			if (bits[i] != 1)
				continue;
			if (!FS_Addon_ResolveEx(fs_gsgames[i], path, sizeof(path), true))
				continue;
		}
		Q_strncpyz(specs[n++], fs_gsgames[i], sizeof(specs[0]));
	}
	return n;
}
void FS_AutoMountForMap(const char *mapname)
{
	FS_AutoMountForMapEx(mapname, false);
}
void FS_AutoMountForMapEx(const char *mapname, qboolean localimports)
{
	char gsspec[4][MAX_OSPATH];
	int numgs, firstgs;
	char *file, *net, *line, *nl, *e, *spec;
	char stampfile[15], stampnet[15];
	char tmp[MAX_QPATH], want[MAX_QPATH];
	char wantspec[FS_MAXAUTOMOUNT][MAX_OSPATH];	//ftesurf (P183): the specs this map asks for...
	char wantpath[FS_MAXAUTOMOUNT][MAX_OSPATH];	//...each resolved, so it can be compared against fs_automounted[]
	char cachedir[FS_MAXAUTOMOUNT][MAX_OSPATH];	//ftesurf (P197): ...and, on a proven load, what gets mounted in its place
	qboolean cached = false;
	int numwant = 0, i, j;

	/* ftesurf (P186): close out the PREVIOUS map's harvest first.

	This is the right boundary for two reasons.  The pack it was reading from is still
	mounted -- FS_AutoUnmountStale, which drops it, does not run until SV_SpawnServer --
	so this is the last moment the copy can be made at all.  And nothing of the incoming
	map has been touched yet: SV_Map_f's own COM_FCheckExists for the .bsp comes after us,
	and a map can live INSIDE a mounted addon, so doing this any later would file the new
	map's BSP under the old map's manifest.

	Before the fs_automount early-out, because the previous map's harvest has to be flushed
	even if the cvar was turned off in between. */
	FS_Cache_EndMap();
	*fs_boxfirst = *fs_boxsecond = 0;
	fs_gswant = false;	//P1656

	//ftesurf (P231): "I do not know" is the honest answer on every path that gives up below,
	//and it has to be written BEFORE the first of them -- see fs_automount_state.
	Cvar_ForceSet(&fs_automount_state, "4");
	Cvar_ForceSet(&fs_automount_spec, "");

	if ((!fs_automount.ival && !localimports) || !mapname || !*mapname)
	{
		fs_numautomountwant = 0;
		return;
	}

	//`level` reaches us as a bare name almost always, but `map maps/x.bsp` and
	//the package-qualified `map x#pak` forms are both legal, so normalise
	//rather than assume.
	Q_strncpyz(tmp, mapname, sizeof(tmp));
	e = strchr(tmp, '#');
	if (e)
		*e = 0;
	COM_StripExtension(COM_SkipPath(tmp), want, sizeof(want));
	if (!*want)
		return;

	numgs = localimports && !strncmp(want, "localgs_", 8) ? FS_GoldSrc_Wants(want, gsspec, true) : 0;
	localimports = numgs > 0;
	// Playing a local package explicitly requests its mount, not general map automount.
	if (!fs_automount.ival && !localimports)
	{
		fs_numautomountwant = 0;
		return;
	}
	file = localimports ? NULL : FS_LoadTable(FS_MAPDEPS_FILE);
	//ftesurf (P1099): the menu writes the Pi's table beside the shipped one, which the
	//launcher would put back if edited.  The newer stamp wins.  The menu's copy must start
	//with the table's header; either table may name only FS_MapDepsNetSpec's games.
	net = localimports ? NULL : FS_LoadTable(FS_MAPDEPS_NET);
	if (net && strncmp(net, "FTESURF-MAPDEPS 1", 17))
	{
		BZ_Free(net);
		net = NULL;
	}
	if (net)
	{
		FS_MapDepsStamp(file, stampfile);
		FS_MapDepsStamp(net, stampnet);
		if (strcmp(stampnet, stampfile) > 0)
		{
			if (file)
				BZ_Free(file);
			file = net;
		}
		else
			BZ_Free(net);
	}
	if (!localimports)
		numgs = FS_GoldSrc_Wants(want, gsspec, false);
	if (!file && !numgs)
	{
		fs_numautomountwant = 0;	//no table: this map wants nothing, so the last GoldSrc map's mounts go
		*fs_hv_pending = 0;
		return;
	}

	for (line = file; line && *line; line = nl)
	{
		nl = strchr(line, '\n');
		if (nl)
			*nl++ = 0;
		while (*line == ' ' || *line == '\t' || *line == '\r')
			line++;
		if (strncmp(line, "dep ", 4))
			continue;	//header, comment, or a keyword from a later version
		line += 4;

		while (*line == ' ' || *line == '\t')
			line++;
		for (e = line; *e && *e != ' ' && *e != '\t'; e++)
			;
		if (!*e)
			continue;	//a name with no spec after it
		*e++ = 0;
		if (Q_strcasecmp(line, want))
			continue;

		//The spec is the REST of the line, not the next token: every real one
		//has spaces in it ("steam:Team Fortress 2/tf").
		while (*e == ' ' || *e == '\t')
			e++;
		spec = e;
		for (e = spec + strlen(spec); e > spec && (e[-1]==' '||e[-1]=='\t'||e[-1]=='\r'); )
			*--e = 0;
		if (!*spec || !FS_MapDepsNetSpec(spec))
			continue;

		//ftesurf (P183): collect, don't mount yet.  Resolving here as well as in
		//FS_Addon_Mount is what lets the unmount pass below compare like with
		//like -- fs_automounted[] holds resolved absolute paths, because two
		//different specs ("steam:X/y" and the absolute form) can name one game.
		//QUIET resolve: a pack that is not installed is a normal, already-
		//reported condition, and the mount below says so properly.
		if (numwant < FS_MAXAUTOMOUNT)
		{
			Q_strncpyz(wantspec[numwant], spec, sizeof(wantspec[0]));
			if (!FS_Addon_ResolveEx(spec, wantpath[numwant], sizeof(wantpath[0]), true))
				wantpath[numwant][0] = 0;
			numwant++;
		}
		//No break: a map may name more than one pack, and mounting both is
		//cheaper than being wrong about which one wins.
	}
	if (file)
		BZ_Free(file);
	firstgs = numwant;
	for (i = 0; i < numgs && numwant < FS_MAXAUTOMOUNT; i++, numwant++)
	{	//P1656: the package, then the Half-Life folders it takes files from
		Q_strncpyz(wantspec[numwant], gsspec[i], sizeof(wantspec[0]));
		if (!FS_Addon_ResolveEx(gsspec[i], wantpath[numwant], sizeof(wantpath[0]), true))
			wantpath[numwant][0] = 0;
	}
	numgs = numwant - firstgs;
	fs_gswant = numgs > 0;

	//ftesurf (P186): the name the harvest will be filed under, if this load commits.  `want` is
	//already normalised out of the `maps/x.bsp` and `x#pak` forms, and it is promoted to
	//fs_hv_map only by FS_Cache_BeginMap -- so a mistyped map name, which never reaches
	//SV_SpawnServer, writes no manifest.  Set before the completeness check below, which reads
	//the manifest belonging to exactly this name.
	Q_strncpyz(fs_hv_pending, want, sizeof(fs_hv_pending));
	if (numgs)
		*fs_hv_pending = 0;	//P1656: Half-Life's folders are small loose dirs; nothing to cache

	/* ftesurf (P197): decide cached-or-not FIRST, because it changes what "this map wants".

	P184 hands the resolved want-set to FS_AutoUnmountStale, which does the dropping later from
	SV_SpawnServer once this map is known to exist.  It is recorded even when empty -- "this map
	wants nothing" is exactly the case that should drop everything, and it is also the case a
	mistyped map name produces, which is why the drop cannot happen from here.

	P186 answered a proven load by mounting nothing at all and leaving the want-set empty,
	which worked only because a globally-mounted cache was already there to serve the files.
	There is no global cache mount any more, so a proven load mounts each pack's cache
	DIRECTORY in that pack's place -- and the want-set has to name those directories, or
	P184's drop pass would unmount them again on the very next map for not being wanted. */
	// Older cache manifests prove an unordered pack set, not which game
	// supplied the hull. Use the actual packs on this ambiguous pair.
	for (i = 0; i < numwant; i++)
	{
		if (!*wantpath[i] || (Q_strcasecmp(wantspec[i], "steam:Portal 2/portal2") && Q_strcasecmp(wantspec[i], "steam:Portal/portal")))
			continue;
		if (!*fs_boxfirst) Q_strncpyz(fs_boxfirst, wantpath[i], sizeof(fs_boxfirst));
		else if (Q_strcasecmp(wantpath[i], fs_boxfirst)) Q_strncpyz(fs_boxsecond, wantpath[i], sizeof(fs_boxsecond));
	}
	cached = fs_assetcache.ival && numwant && !numgs && !*fs_boxsecond && FS_Cache_MapIsComplete(want, wantpath, numwant);
	for (i = 0; i < numwant; i++)
	{
		cachedir[i][0] = 0;
		if (cached && *wantpath[i] && !FS_Cache_PackDir(wantpath[i], cachedir[i], sizeof(cachedir[i])))
			cachedir[i][0] = 0;
	}

	fs_numautomountwant = 0;
	for (i = 0; i < numwant; i++)
	{
		const char *p = *cachedir[i] ? cachedir[i] : wantpath[i];
		if (*p)
			Q_strncpyz(fs_automountwant[fs_numautomountwant++], p, sizeof(fs_automountwant[0]));
	}

	/* ftesurf (P186/P197): and the payoff.  If the cache has been PROVEN to cover this map --
	v2 manifest, state 1, same pack set, same fs_addons.txt, and the files still on disk --
	then each pack's cache directory is mounted where that pack would have been, and the pack
	itself is never opened.  That is ~1.4s of directory walk and ~14MB of allocation saved per
	proven pack, which is the whole point of the feature. */
	if (cached)
		Con_Printf("fs_automount: %s is cached, not mounting %s\n", want,
					numwant==1?wantspec[0]:va("%i packs", numwant));

	for (i = 0; i < numwant; i++)
	{
		const char *path = *cachedir[i] ? cachedir[i] : wantpath[i];
		//Said out loud, not DPrintf'd: mounting one of these takes several
		//seconds, and a silent stall during a map load is indistinguishable
		//from a hang.  FS_Addon_Mount dup-skips, so the second load of the
		//same map says this and returns immediately.
		qboolean already = *path && FS_Addon_IsMounted(path);
#ifdef HAVE_CLIENT
		if (!already && *path)	//Patch 1453: a game this PC has (an unresolved one mounts nothing)
			FS_AutoMountStep(wantspec[i], *cachedir[i] != 0);
#endif

		if (!fs_thread_mutex || Sys_LockMutex(fs_thread_mutex))
		{
			if (*cachedir[i])
			{
				//ftesurf (P197): in the pack's own slot, so nothing above or below it moves.
				Con_DPrintf("fs_automount: %s from cache instead of \"%s\"\n", want, wantspec[i]);
				FS_Cache_MountFor(wantpath[i], cachedir[i], sizeof(cachedir[i]));
			}
			else
			{
				qboolean pk3 = !Q_strcasecmp(COM_GetFileExtension(wantspec[i], NULL), ".pk3");	//P1656
				Con_Printf("fs_automount: %s needs \"%s%s\"\n", want, pk3?"goldsrc/":"", pk3?COM_SkipPath(wantspec[i]):wantspec[i]);
				if (!pk3)
					FS_Addon_MountHD(wantspec[i], ~0u);
				fs_addon_nosiblings = numgs && i >= firstgs;	//P1656: no Half-Life *_downloads for a GoldSrc map
				FS_Addon_Mount(wantspec[i], ~0u);
				fs_addon_nosiblings = false;
			}
			if (fs_thread_mutex)
				Sys_UnlockMutex(fs_thread_mutex);
		}

		//ftesurf (P183): remember it ONLY if we are the ones who put it there.
		//A pack listed in fs_addons.txt, or one the user fs_load'ed by hand, was
		//already mounted before this call and must never be dropped by us.
		//ftesurf (P197): `path` rather than wantpath[i], so a mounted cache directory is
		//dropped by the same pass that drops a pack.  A cache directory is always ours.
		if (*path && !already)
		{
			for (j = 0; j < fs_numautomounted; j++)
				if (!Q_strcasecmp(fs_automounted[j], path))
					break;
			if (j == fs_numautomounted && fs_numautomounted < FS_MAXAUTOMOUNT)
				Q_strncpyz(fs_automounted[fs_numautomounted++], path, sizeof(fs_automounted[0]));
		}
	}

	if (numgs)
	{	//P1656: only what this code mounted moves up; a Half-Life folder from fs_addons.txt keeps its own place
		char ours[4][MAX_OSPATH];
		int numours = 0;
		for (i = firstgs; i < firstgs + numgs; i++)
			for (j = 0; j < fs_numautomounted; j++)
				if (*wantpath[i] && !Q_strcasecmp(fs_automounted[j], wantpath[i]) && numours < countof(ours))
				{
					Q_strncpyz(ours[numours++], wantpath[i], sizeof(ours[0]));
					break;
				}
		FS_Addon_Raise(ours, numours);
		for (i = 0; i < numours; i++)
		{
			for (j = 0; j < fs_numgsours; j++)
				if (!Q_strcasecmp(fs_gsours[j], ours[i]))
					break;
			if (j == fs_numgsours && fs_numgsours < FS_MAXAUTOMOUNT)
				Q_strncpyz(fs_gsours[fs_numgsours++], ours[i], sizeof(fs_gsours[0]));
		}
		fs_gsactive = true;
	}

	/* ftesurf (P231): and say, for the material census, what all of that came to.  Written
	last because state 1 and state 2 are only distinguishable once `cached` is known. */
	{
		char spec[MAX_OSPATH*2];
		int state, bad = -1;
		*spec = 0;
		for (j = 0; j < numwant; j++)
			if (!*wantpath[j])
			{	bad = j;	break;	}
		if (!numwant)
			state = 0;
		else if (bad >= 0)
		{	//an unresolved spec is the one thing here a player can act on, so it is the
			//one we name even when a sibling spec resolved perfectly well.
			state = 3;
			Q_strncpyz(spec, wantspec[bad], sizeof(spec));
		}
		else
		{	//truncation here is fine: this is a diagnostic string, not a path to open.
			state = cached?2:1;
			for (j = 0; j < numwant; j++)	//P1656: a package by its label, never the player's own path
				Q_strncatz(spec, va(j?", %s%s":"%s%s", (numgs && j == firstgs)?"goldsrc/":"",
								(numgs && j == firstgs)?COM_SkipPath(wantspec[j]):wantspec[j]), sizeof(spec));
		}
		Cvar_ForceSetValue(&fs_automount_state, state);
		Cvar_ForceSet(&fs_automount_spec, spec);
	}
}

#ifdef HAVE_CLIENT
#include "fs_source_materials.inc"

// P2341: mapdeps.txt can't describe a new local build. Intersect the world's
// unresolved material names with the optional Source packs in mapdeps.py order.
// Use the already decoded world, not a second BSP reader (compressed lumps,
// downloaded maps, and the map's own pakfile all work the same way here).
typedef struct
{
	hashtable_t names;
	int remaining;
} fs_material_wants_t;

static int QDECL FS_WantedMaterial(const char *name, qofs_t size, time_t mtime, void *ctx, searchpathfuncs_t *pack)
{
	fs_material_wants_t *want = ctx;
	bucket_t *hit = Hash_GetInsensitiveBucket(&want->names, name);
	if (hit && hit->data)
	{
		hit->data = NULL;
		want->remaining--;
	}
	return want->remaining != 0;
}

// Keep only providers that fill a gap. An already-mounted base game doesn't
// imply that its separate downloads or sibling DLC folders are mounted too.
static void FS_TryMaterialGroup(fs_material_wants_t *want, fs_visual_group_t *group,
	const char *root, const char *game, const char *map, char *spec, size_t specsize)
{
	searchpathfuncs_t *handles[countof(group->layer)] = {NULL};
	int j, before = want->remaining, tfmisc = -1, tftextures = -1;
	char path[MAX_OSPATH], dir[MAX_OSPATH];
	for (j = 0; j < group->count; j++)
	{
		fs_visual_layer_t *layer = &group->layer[j];
		if (Q_snprintfz(dir, sizeof(dir), "%s/%s", root, layer->folder))
			continue;
		if (*layer->pack)
		{
			const char *name = layer->pack;
			if (Q_snprintfz(path, sizeof(path), "%s/%s", dir, name) || FS_Addon_IsMounted(path) ||
				!FS_OpenVisualPacks(dir, &name, 1, &path, handles+j))
				continue;
			if (!Q_strcasecmp(name, "tf2_misc_dir.vpk"))
				tfmisc = j;
			if (!Q_strcasecmp(name, "tf2_textures_dir.vpk"))
				tftextures = j;
		}
		else
			handles[j] = FS_OpenVisualDirectory(dir);
	}
	// Preserve P2341's all-or-nothing TF2 pair. A damaged split pack must
	// not mask another game's usable copy. Downloads are independent.
	if ((tfmisc < 0) != (tftextures < 0))
	{
		j = tfmisc < 0 ? tftextures : tfmisc;
		handles[j]->ClosePath(handles[j]);
		handles[j] = NULL;
	}
	for (j = 0; j < group->count && want->remaining; j++)
		if (handles[j])
			handles[j]->EnumerateFiles(handles[j], NULL, FS_WantedMaterial, want);
	if (before == want->remaining || (fs_thread_mutex && !Sys_LockMutex(fs_thread_mutex)))
	{
		for (j = 0; j < group->count; j++)
			if (handles[j])
				handles[j]->ClosePath(handles[j]);
		return;
	}
	for (j = 0; j < group->count; j++)
	{
		fs_visual_layer_t *layer = &group->layer[j];
		const char *id;
		if (!handles[j])
			continue;
		Q_snprintfz(dir, sizeof(dir), "%s/%s", root, layer->folder);
		Q_snprintfz(path, sizeof(path), "%s%s%s", dir, *layer->pack ? "/" : "", layer->pack);
		// Do not let a later full mount reuse this filtered, temporary view.
		id = va("steam:%s/%s/%s", game, layer->folder, layer->pack);
		FS_AddPathHandleOrigin(NULL, id, id, handles[j], "",
			SPF_TEMPORARY|SPF_ADDON|SPF_COPYPROTECTED|SPF_PRIVATE|SPF_UNTRUSTED, 0,
			*layer->pack ? FSORIGIN_OSFILE : FSORIGIN_DIRECTORY, 0, 0, path, dir);
	}
	if (fs_thread_mutex)
		Sys_UnlockMutex(fs_thread_mutex);
	Q_strncatz(spec, va("%ssteam:%s", *spec ? ", " : "", game), specsize);
	Con_Printf("fs_automount: %s needs %s (%i world material%s)\n", map, game,
		before - want->remaining, before - want->remaining == 1 ? "" : "s");
}

void QDECL FS_AutoMountMaterials(const model_t *world)
{
	extern cvar_t cl_automount;
	struct { bucket_t bucket; char path[MAX_QPATH]; } *entries;
	fs_material_wants_t want = {0};
	char spec[MAX_OSPATH*2] = "";
	int i;

	// A table row (or its cache) proves only the listed dependencies. Its
	// actual files, like everything already mounted, win in FS_FLocateFile.
	if (!fs_automount.ival || isDedicated || fs_puremode >= 2 || world->numtextures <= 0)
		return;
#ifdef HAVE_SERVER
	if (sv.state != ss_dead)
	{
		if (Q_strcasecmp(sv.modelname, world->publicname))
			return;
	}
	else
#endif
	if (!cl_automount.ival || !cl.model_name[1] || Q_strcasecmp(cl.model_name[1], world->publicname))
		return;

	COM_AssertMainThread("FS_AutoMountMaterials");
	entries = Z_Malloc(sizeof(*entries) * world->numtextures);
	Hash_InitTable(&want.names, world->numtextures, Z_Malloc(Hash_BytesForBuckets(world->numtextures)));
	for (i = 0; i < world->numtextures; i++)
	{
		char name[MAX_QPATH], file[MAX_QPATH];
		const char *stem;
		Q_strncpyz(name, world->textures[i]->name, sizeof(name));
		name[strcspn(name, "#")] = 0;	// e.g. #WARP
		if (!*name || !Q_strncasecmp(name, "sky/", 4))
			continue;	// sky shaders are generated, not VMTs
		stem = (!Q_strncasecmp(name, "materials/", 10) || !Q_strncasecmp(name, "materials\\", 10)) ? name+10 : name;
		if (Q_snprintfz(file, sizeof(file), "materials/%s%s", stem, Q_strcasecmp(COM_GetFileExtension(stem, NULL), ".vmt") ? ".vmt" : "") ||
			!FS_GetCleanPath(file, true, entries[i].path, sizeof(entries[i].path)) ||
			FS_FLocateFile(entries[i].path, FSLF_DONTREFERENCE|FSLF_QUIET, NULL) || Hash_GetInsensitive(&want.names, entries[i].path))
			continue;
		Hash_AddInsensitive(&want.names, entries[i].path, &entries[i], &entries[i].bucket);
		want.remaining++;
	}
	if (want.remaining)
	{
		char dir[MAX_OSPATH];
		fs_momentum_paths_t *paths = Z_Malloc(sizeof(*paths));
		FS_ReadMomentumPaths(paths, dir, sizeof(dir));
		if (paths->custom || paths->hammer)
		{
			fs_visual_group_t local = {0};
			if (paths->custom)
				FS_VisualCustom(&local, dir);
			if (paths->hammer)
				FS_AddVisualLayer(&local, "hammer", "");
			if (FS_VisualInstallRoot(dir))
				FS_TryMaterialGroup(&want, &local, dir, "Momentum Mod Playtest/momentum", world->name, spec, sizeof(spec));
		}
		for (i = 0; i < MAT_GAMES && want.remaining; i++)
		{
			const char *game = fs_visual_games[i].game;
			fs_visual_group_t *group = &paths->app[i];
			if (!Sys_SteamHasFile(dir, sizeof(dir), game, "") ||
				(i == MAT_CSS && !fs_cssauto.ival && !FS_Addon_IsMounted(dir)) || !FS_VisualInstallRoot(dir))
				continue;
			FS_DefaultVisualLayers(group, i);
			FS_TryMaterialGroup(&want, group, dir, game, world->name, spec, sizeof(spec));
		}
		Z_Free(paths);
	}
	Z_Free(want.names.bucket);
	Z_Free(entries);
	if (*spec && (fs_automount_state.ival == 0 || fs_automount_state.ival == 4))
	{
		Cvar_ForceSet(&fs_automount_spec, spec);
		Cvar_ForceSet(&fs_automount_state, "1");
	}
}
#endif

//rewrite fs_addons.txt, optionally adding `add` (deduped) and/or removing `del`.
//ftesurf (P184): `out` was a fixed char[8192] filled with Q_strncatz, which SILENTLY
//TRUNCATES.  fs_addons.txt is mostly explanatory comments and this one had grown to
//8372 bytes, so `fs_load` rewrote the file cut off at 8192 -- losing the tail of the
//comment block AND the very line it was appending -- while still reporting "mounted
//and saved; auto-remounts next launch".  fs_unload had the same shape.  Caught by a
//P184 regression test that could not see its own fs_load take effect.
//
//Sized from the input instead.  The output can only ever be the input minus dropped
//lines plus at most one added line: each line is copied back with its single '\n'
//restored, and trailing whitespace is trimmed, so insize + strlen(add) + 2 is a hard
//upper bound rather than an estimate.
static void FS_Addon_SaveList(const char *add, const char *del)
{
	char *file, *line, *nl, *e;
	char *out;
	size_t outsize, used = 0, insize = 0;
	qboolean have = false;

	file = FS_LoadMallocFile(FS_ADDONS_FILE, &insize);
	outsize = insize + (add?strlen(add):0) + 2;
	out = Z_Malloc(outsize);
	out[0] = 0;

	if (file)
	{
		for (line = file; line && *line; line = nl)
		{
			nl = strchr(line, '\n');
			if (nl)
				*nl++ = 0;
			for (e = line + strlen(line); e > line && (e[-1]==' '||e[-1]=='\t'||e[-1]=='\r'); )
				*--e = 0;
			if (!*line)
				continue;
			if (del && !Q_strcasecmp(line, del))
				continue;
			if (add && !Q_strcasecmp(line, add))
				have = true;
			Q_strncatz(out+used, line, outsize-used);
			used += strlen(out+used);
			Q_strncatz(out+used, "\n", outsize-used);
			used += strlen(out+used);
		}
		BZ_Free(file);
	}
	if (add && !have)
	{
		Q_strncatz(out+used, add, outsize-used);
		used += strlen(out+used);
		Q_strncatz(out+used, "\n", outsize-used);
		used += strlen(out+used);
	}
	FS_WriteFile(FS_ADDONS_FILE, out, (int)used, FS_GAMEONLY);
	Z_Free(out);
}

//grab the addon path argument, supporting an UNQUOTED path with spaces
//(e.g. `fs_load C:\games\Call of Duty\Main`) as well as a quoted one.
static const char *FS_Addon_Arg(void)
{
	static char arg[MAX_OSPATH];
	char *e;
	if (Cmd_Argc() > 2)
		Q_strncpyz(arg, Cmd_Args(), sizeof(arg));	//multiple tokens => unquoted spaced path; take the whole tail
	else
		Q_strncpyz(arg, Cmd_Argv(1), sizeof(arg));	//single token or a quoted path
	for (e = arg+strlen(arg); e > arg && (e[-1]==' '||e[-1]=='\t'||e[-1]=='"'); )
		*--e = 0;					//trim trailing space/tab/quote
	while (*arg=='"') memmove(arg, arg+1, strlen(arg));	//trim a leading quote
	return arg;
}

static void FS_Load_f(void)
{
	const char *arg;
	if (FS_RefuseInsecure())
		return;
	arg = FS_Addon_Arg();
	if (!*arg)
	{
		Con_Printf("usage: fs_load <steam:Game/dir | C:\\path\\to\\game | reldir | quake-player>\n");
		return;
	}
	if (!FS_Addon_Mount(arg, ~0u))
	{
		if (!strncmp(arg, "steam:", 6))
			FS_SteamHint();	//ftesurf (P276)
		return;
	}
	FS_Addon_SaveList(arg, NULL);
	com_fschanged = true;
	Con_Printf("fs_load: \"%s\" mounted (low priority) and saved; auto-remounts next launch\n", arg);
}

#ifndef SERVERONLY
// ONE installed asset pack, add-only/private. No caller path, save-list write,
// exec, discovery dump or searchpath rebuild; generic fs commands stay guarded.
static void FS_KnifeMount_f(void)
{
	static const char spec[] = "steam:Counter-Strike Global Offensive/csgo";
	char path[MAX_OSPATH];
	qboolean mounted;
	double now;

	if (Cmd_Argc() != 1)
	{
		Con_Printf("fs_knife_mount: takes no arguments\n");
		return;
	}
	now = Sys_DoubleTime();
	if (Cmd_IsInsecure() && now < fs_knife_assets_retry)
		return;
	fs_knife_assets_retry = now + 30;
	if (!FS_Addon_ResolveEx(spec, path, sizeof(path), true))
	{
		Cvar_ForceSet(&fs_legacy_viewmodels, "-1");	//CSQC stops asking on its own
		Con_Printf("fs_knife_mount: installed CS:GO Legacy content not found\n");
		return;
	}
	if (fs_thread_mutex && !Sys_LockMutex(fs_thread_mutex))
		return;
	mounted = FS_Addon_Mount(spec, ~0u);
	if (mounted)
	{
		Q_strncpyz(fs_knife_assets_path, path, sizeof(fs_knife_assets_path));
		Cvar_ForceSet(&fs_knife_texture, FS_FLocateFile(fs_knife_texture_alias, FSLF_IFFOUND, NULL) ? "1" : "0");
		Cvar_ForceSet(&fs_legacy_viewmodels, FS_FLocateFile("materials/ftesurf/legacy/customization/paints/anodized_multi/smoke2.vtf", FSLF_IFFOUND, NULL) ? "1" : "-1");
		fs_knife_assets_retry = now + 1;
	}
	else
		Cvar_ForceSet(&fs_legacy_viewmodels, "-1");
	if (fs_thread_mutex)
		Sys_UnlockMutex(fs_thread_mutex);
	if (mounted)
		Con_Printf("fs_knife_mount: Legacy assets ready (session only, low priority)\n");
}

// A fixed client asset request, not a general filesystem console command.
static void FS_PortalMount_f(void)
{
	static const char *const specs[] = { "steam:Portal/portal", "steam:Portal 2/portal2" };
	static const char *const packs[] = { "portal_pak_dir.vpk", "pak01_dir.vpk" };
	static const char *const models[] = { "models/ftesurf/pg1/v_portalgun.mdl", "models/ftesurf/pg2/v_portalgun.mdl" };
	char path[MAX_OSPATH];
	qboolean mounted;
	int game;
	double now;

	if (Cmd_Argc() != 1 || fs_puremode >= 2)
		return;
	game = !strcmp(Cmd_Argv(0), "fs_portal2_mount");
	if ((fs_portal_mounts.ival & (1 << game)) && FS_FLocateFile(models[game], FSLF_IFFOUND, NULL))
		return;
	now = Sys_DoubleTime();
	if (Cmd_IsInsecure() && now < fs_portal_retry[game])
		return;
	fs_portal_retry[game] = now + 15;
	if (!Sys_SteamHasFile(path, sizeof(path), specs[game] + 6, packs[game]))
		return;
	if (fs_thread_mutex && !Sys_LockMutex(fs_thread_mutex))
		return;
	mounted = FS_Addon_MountSourcePack(specs[game], path, packs[game]);
	if (mounted)
		Q_snprintfz(fs_portal_pack[game], sizeof(fs_portal_pack[game]), "%s/%s", path, packs[game]);
	if (fs_thread_mutex)
		Sys_UnlockMutex(fs_thread_mutex);
	if (mounted && FS_FLocateFile(models[game], FSLF_IFFOUND, NULL))
	{
		Cvar_ForceSet(&fs_portal_mounts, va("%d", fs_portal_mounts.ival | (1 << game)));
		Con_Printf("Portal gun: %s assets ready for this session\n", game ? "Portal 2" : "Portal");
	}
}

// CSQC cannot use fs_load: that accepts arbitrary paths and saves them. This
// request is fixed to installed Steam CS:S, doesn't pull in _downloads, and
// does not purge models or change search order. Already loaded maps stay put.
static void FS_CSSWeaponMount_f(void)
{
	static const char spec[] = "steam:Counter-Strike Source/cstrike";
	char path[MAX_OSPATH];
	qboolean mounted = false, nosiblings;
	double now;

	if (Cmd_Argc() != 1)
	{
		Con_Printf("fs_css_weapon_mount: takes no arguments\n");
		return;
	}
	if (fs_puremode >= 2)
	{	//the alias refuses pure servers anyway; say so instead of "not found"
		Cvar_ForceSet(&fs_css_weapon_assets, "-1");
		Con_Printf("fs_css_weapon_mount: not available on a pure server\n");
		return;
	}
	if (*fs_css_weapon_assets_path && FS_FLocateFile("models/ftesurf/css/v_pist_glock18.mdl", FSLF_IFFOUND, NULL))
		return;
	now = Sys_DoubleTime();
	if (Cmd_IsInsecure() && now < fs_css_weapon_assets_retry)
		return;
	fs_css_weapon_assets_retry = now + 30;
	if (FS_Addon_ResolveEx(spec, path, sizeof(path), true))
	{
		if (fs_thread_mutex && !Sys_LockMutex(fs_thread_mutex))
			return;
		nosiblings = fs_addon_nosiblings;
		fs_addon_nosiblings = true;
		mounted = FS_Addon_Mount(spec, ~0u);
		fs_addon_nosiblings = nosiblings;
		if (mounted)
			Q_strncpyz(fs_css_weapon_assets_path, path, sizeof(fs_css_weapon_assets_path));
		if (fs_thread_mutex)
			Sys_UnlockMutex(fs_thread_mutex);
	}
	mounted = mounted && FS_FLocateFile("models/ftesurf/css/v_pist_glock18.mdl", FSLF_IFFOUND, NULL);
	Cvar_ForceSet(&fs_css_weapon_assets, mounted ? "1" : "-1");
	Con_Printf(mounted ? "fs_css_weapon_mount: CS:S assets ready (session only)\n" :
		"fs_css_weapon_mount: installed Counter-Strike: Source assets not found\n");
}

// The rocket launcher's models and sounds, fixed to the installed Steam games (as fs_css_weapon_mount):
// no arguments, no saved mount, never a server's choice, nothing on a pure server. fs_rocket_mount: Quake
// and its remaster (two pak allowlists); fs_rocket_tf2_mount: TF2's misc/texture/sound packs whole, at the
// lowest priority as fs_portal_mount's, asked for only when TF2's look is chosen (a large pack directory).
static void FS_RocketMount_f(void)
{
	char path[MAX_OSPATH];
	qboolean tf2 = !strcmp(Cmd_Argv(0), "fs_rocket_tf2_mount");
	int found = fs_rocket_assets.ival > 0 ? fs_rocket_assets.ival : 0, want = tf2 ? 4 : 3;
	double now;

	if (Cmd_Argc() != 1)
	{
		Con_Printf("%s: takes no arguments\n", Cmd_Argv(0));
		return;
	}
	if (fs_puremode >= 2)
	{
		if (!found)
			Cvar_ForceSet(&fs_rocket_assets, "-1");
		Con_Printf("%s: not available on a pure server\n", Cmd_Argv(0));
		return;
	}
	now = Sys_DoubleTime();
	if (Cmd_IsInsecure() && now < fs_rocket_assets_retry[tf2])
		return;
	fs_rocket_assets_retry[tf2] = now + 30;
	if (fs_thread_mutex && !Sys_LockMutex(fs_thread_mutex))
		return;
	found &= ~want;
	if (!tf2)
	{
#ifdef PACKAGE_Q1PAK
		found |= FS_Addon_MountRocketQuake();
#endif
	}
	else if (Sys_SteamHasFile(path, sizeof(path), "Team Fortress 2/tf", "tf2_misc_dir.vpk") &&
	         FS_Addon_MountSourcePack("steam:Team Fortress 2/tf", path, "tf2_misc_dir.vpk"))
	{
		FS_Addon_MountSourcePack("steam:Team Fortress 2/tf", path, "tf2_textures_dir.vpk");
		FS_Addon_MountSourcePack("steam:Team Fortress 2/tf", path, "tf2_sound_misc_dir.vpk");
		found |= 4;
	}
	if (fs_thread_mutex)
		Sys_UnlockMutex(fs_thread_mutex);
	if (found & 1 && !FS_FLocateFile("progs/wos_rl/q1/v_rock2.mdl", FSLF_IFFOUND, NULL))
		found &= ~1;
	if (found & 2 && !FS_FLocateFile("progs/wos_rl/qr/v_rock2.md5mesh", FSLF_IFFOUND, NULL))
		found &= ~2;
	if (found & 4 && !FS_FLocateFile("models/weapons/v_models/v_rocketlauncher_soldier.mdl", FSLF_IFFOUND, NULL))
		found &= ~4;
	Cvar_ForceSet(&fs_rocket_assets, found ? va("%d", found) : "-1");
	if (tf2)
		Con_Printf("%s: Team Fortress 2 %s (session only)\n", Cmd_Argv(0), (found & 4) ? "ready" : "not installed");
	else
		Con_Printf("%s: Quake %s, Quake remaster %s (session only)\n", Cmd_Argv(0),
			(found & 1) ? "ready" : "not installed", (found & 2) ? "ready" : "not installed");
}
#endif

static void FS_Unload_f(void)
{
	const char *arg;
	if (FS_RefuseInsecure())
		return;
	arg = FS_Addon_Arg();
	if (!*arg)
	{
		Con_Printf("usage: fs_unload <name-exactly-as-loaded>  (see fs_loadlist)\n");
		return;
	}
	FS_Addon_SaveList(NULL, arg);
	Cbuf_AddText("fs_restart\n", RESTRICT_LOCAL);	//rebuild searchpaths without it
	Con_Printf("fs_unload: \"%s\" removed; reloading filesystem\n", arg);
}

static void FS_LoadList_f(void)
{
	char *file, *line, *nl;
	file = FS_LoadMallocFile(FS_ADDONS_FILE, NULL);
	if (!file)
	{
		Con_Printf("fs_load: no addon games loaded\n");
		return;
	}
	Con_Printf("addon games (low priority, %s):\n", FS_ADDONS_FILE);
	for (line = file; line && *line; line = nl)
	{
		nl = strchr(line, '\n');
		if (nl)
			*nl++ = 0;
		if (*line && line[0]!='#')
			Con_Printf("  %s\n", line);
	}
	BZ_Free(file);
}

#ifdef FTESURF_STEAMLIBS
//=================================================================
//ftesurf (P276): fs_steamlibs -- say WHERE it looked, and let the player fix it
//=================================================================
// "fs_load: steam game "Momentum Mod Playtest/momentum" not found/installed" has
// four quite different causes -- no Steam key in this user's registry, a library
// folder Steam does not list, the game genuinely not installed, or the game
// folder renamed -- and the message distinguishes none of them.  With no
// argument this prints the whole search: which override file is in play, whether
// each root in it is real, and how every fs_addons.txt spec currently resolves.
// `add <path>` appends a root, which is the one-line fix.
static qboolean FS_SteamRootLooksReal(const char *root, char *out, size_t outsize)
{	//"real" = it is a directory with at least one entry, tried both ways round.
	char clean[MAX_OSPATH];
	Sys_SteamCleanRoot(clean, sizeof(clean), root);
	Q_snprintfz(out, outsize, "%s/steamapps/common", clean);
	if (!Sys_EnumerateFiles(out, "*", FS_DirDoesHaveGame, NULL, NULL))
		return true;
	Q_strncpyz(out, clean, outsize);
	return !Sys_EnumerateFiles(out, "*", FS_DirDoesHaveGame, NULL, NULL);
}
static void FS_SteamLibs_ShowFile(const char *path)
{
	char probe[MAX_OSPATH];
	char *file, *line, *nl, *e;
	int roots = 0;

	file = FS_MallocFile(path, FS_SYSTEM, NULL);
	if (!file)
	{
		Con_Printf("  %s ^7(absent)\n", path);
		return;
	}
	Con_Printf("  %s:\n", path);
	for (line = file; line && *line; line = nl)
	{
		nl = strchr(line, '\n');
		if (nl)
			*nl++ = 0;
		while (*line == ' ' || *line == '\t' || *line == '\r')
			line++;
		for (e = line + strlen(line); e > line && (e[-1]==' '||e[-1]=='\t'||e[-1]=='\r'||e[-1]=='"'); )
			*--e = 0;
		while (*line == '"')
			memmove(line, line+1, strlen(line));
		if (!*line || *line == '#' || (line[0]=='/' && line[1]=='/'))
			continue;
		roots++;
		if (FS_SteamRootLooksReal(line, probe, sizeof(probe)))
			Con_Printf("    ^2ok^7      %s  ^h(games in %s)\n", line, probe);
		else
			Con_Printf("    ^1missing^7 %s\n", line);
	}
	if (!roots)
		Con_Printf("    ^h(no roots -- every line is blank or a comment)\n");
	FS_FreeFile(file);
}
static void FS_SteamLibs_f(void)
{
	char path[MAX_OSPATH];
	char resolved[MAX_OSPATH];
	char *file, *line, *nl, *e;
	const char *args = Cmd_Args();
	int i;

	if (FS_RefuseInsecure())
		return;

	if (!Q_strcasecmp(Cmd_Argv(1), "add") && Cmd_Argc() > 2)
	{
		vfsfile_t *f;
		char root[MAX_OSPATH];
		char probe[MAX_OSPATH];

		//take everything after "add" verbatim: an unquoted Windows path with spaces
		//arrives as several tokens and re-joining Cmd_Argv would lose the runs.
		while (*args && *args != ' ' && *args != '\t')
			args++;
		while (*args == ' ' || *args == '\t')
			args++;
		Q_strncpyz(root, args, sizeof(root));
		for (e = root+strlen(root); e > root && (e[-1]==' '||e[-1]=='\t'||e[-1]=='"'); )
			*--e = 0;
		while (*root == '"')
			memmove(root, root+1, strlen(root));
		if (!*root)
		{
			Con_Printf("usage: fs_steamlibs add <path to a Steam library, or to the folder your game dirs sit in>\n");
			return;
		}
		if (!FS_SteamLibsFilePath(path, sizeof(path), 0) && !FS_SteamLibsFilePath(path, sizeof(path), 1))
		{
			Con_Printf(CON_ERROR"fs_steamlibs: nowhere to write %s yet\n", FS_STEAMLIBS_FILE);
			return;
		}
		//Refuse to write a root that resolves to nothing.  A silently-saved typo is
		//the failure mode this command exists to end, not one to add.
		if (!FS_SteamRootLooksReal(root, probe, sizeof(probe)))
		{
			Con_Printf(CON_ERROR"fs_steamlibs: \"%s\" is not a readable directory.\n", root);
			Con_Printf("give either a Steam library root (the folder CONTAINING steamapps),\n"
					   "or the folder your game directories sit in (…/steamapps/common).\n");
			return;
		}

		file = FS_MallocFile(path, FS_SYSTEM, NULL);
		if (file)
		{	//already listed?  saying so beats a file that grows a duplicate per attempt.
			for (line = file; line && *line; line = nl)
			{
				nl = strchr(line, '\n');
				if (nl)
					*nl++ = 0;
				for (e = line + strlen(line); e > line && (e[-1]==' '||e[-1]=='\t'||e[-1]=='\r'); )
					*--e = 0;
				if (!Q_strcasecmp(line, root))
				{
					Con_Printf("fs_steamlibs: \"%s\" is already listed\n", root);
					FS_FreeFile(file);
					return;
				}
			}
			FS_FreeFile(file);
		}
		f = VFSOS_Open(path, "ab");
		if (!f)
		{
			Con_Printf(CON_ERROR"fs_steamlibs: could not write %s\n", path);
			return;
		}
		VFS_PRINTF(f, "%s\n", root);
		VFS_CLOSE(f);
		Con_Printf("fs_steamlibs: added \"%s\" to %s\n", root, path);
		Con_Printf("run ^2fs_restart^7 (or relaunch) to mount what it finds.\n");
		return;
	}
	if (!Q_strcasecmp(Cmd_Argv(1), "remove") && Cmd_Argc() > 2)
	{	//FTESurf Patch 1636: drop a root, as its warnings say; comments and other lines are kept as written
		char root[MAX_OSPATH], want[MAX_OSPATH], typed[MAX_OSPATH], raw[MAX_OSPATH], have[MAX_OSPATH], prevp[MAX_OSPATH];
		char *out, *t;
		int removed = 0, here;
		vfsfile_t *f;

		while (*args && *args != ' ' && *args != '\t')
			args++;
		while (*args == ' ' || *args == '\t')
			args++;
		Q_strncpyz(root, args, sizeof(root));
		for (e = root+strlen(root); e > root && (e[-1]==' '||e[-1]=='\t'||e[-1]=='"'); )
			*--e = 0;
		while (*root == '"')
			memmove(root, root+1, strlen(root));
		Sys_SteamCleanRoot(typed, sizeof(typed), root);	//a hand-written "~/..." line matches as typed
		if (root[0] == '~' && (!root[1] || root[1] == '/' || root[1] == '\\'))
		{	//the warnings print the home folder as ~ (FS_SteamLibs_Show)
#ifdef _WIN32
			const char *home = getenv("USERPROFILE");
#else
			const char *home = getenv("HOME");
#endif
			if (home && *home)
			{	//cleaned as FS_SteamLibs_Show compares it: a trailing separator would double up
				Sys_SteamCleanRoot(have, sizeof(have), home);
				Q_snprintfz(raw, sizeof(raw), "%s%s", have, root + 1);
				Q_strncpyz(root, raw, sizeof(root));
			}
		}
		Sys_SteamCleanRoot(want, sizeof(want), root);
		*prevp = 0;
		for (i = 0; i < 2; i++)
		{
			if (!FS_SteamLibsFilePath(path, sizeof(path), i) || !Q_strcasecmp(path, prevp))
				continue;
			Q_strncpyz(prevp, path, sizeof(prevp));
			if (!(file = FS_MallocFile(path, FS_SYSTEM, NULL)))
				continue;
			out = BZ_Malloc(strlen(file) + 2);
			*out = 0;
			here = 0;
			for (line = file; line && *line; line = nl)
			{
				nl = strchr(line, '\n');
				if (nl)
					*nl++ = 0;
				for (t = line; *t == ' ' || *t == '\t' || *t == '"'; t++)
					;
				Q_strncpyz(raw, t, sizeof(raw));
				for (e = raw+strlen(raw); e > raw && (e[-1]==' '||e[-1]=='\t'||e[-1]=='\r'||e[-1]=='"'); )
					*--e = 0;
				Sys_SteamCleanRoot(have, sizeof(have), raw);
#ifdef _WIN32
				if (*want && (!Q_strcasecmp(have, want) || !Q_strcasecmp(have, typed)))
#else
				if (*want && (!strcmp(have, want) || !strcmp(have, typed)))
#endif
				{
					here++;
					continue;
				}
				strcat(out, line);
				if (nl)
					strcat(out, "\n");
			}
			if (here && (f = VFSOS_Open(path, "wb")))
			{
				VFS_WRITE(f, out, strlen(out));
				VFS_CLOSE(f);
				Con_Printf("fs_steamlibs: removed \"%s\" from %s\n", root, path);
				removed += here;
			}
			else if (here)
				Con_Printf(CON_ERROR"fs_steamlibs: could not write %s\n", path);
			BZ_Free(out);
			FS_FreeFile(file);
		}
		if (removed)
		{
			FS_SteamLibs_Reset();
			Con_Printf("run ^2fs_restart^7 (or relaunch) to remount without it.\n");
		}
		else
			Con_Printf("fs_steamlibs: \"%s\" is not listed in %s\n", root, FS_STEAMLIBS_FILE);
		return;
	}
	if (Cmd_Argc() > 1)
	{
		Con_Printf("usage: fs_steamlibs [add <path> | remove <path>]\n");
		return;
	}

	Con_Printf("^2Steam library overrides^7 (tried before the registry / libraryfolders.vdf):\n");
	if (*fs_steamlibs_note.string)
		Con_Printf("  "CON_WARNING"%s\n", fs_steamlibs_note.string);	//P1636
	*resolved = 0;
	for (i = 0; i < 2; i++)
	{
		if (!FS_SteamLibsFilePath(path, sizeof(path), i))
			continue;
		if (!Q_strcasecmp(path, resolved))
			continue;
		Q_strncpyz(resolved, path, sizeof(resolved));
		FS_SteamLibs_ShowFile(path);
	}
#ifdef FTESURF_STEAMVDF
	{	//ftesurf (P386): which of Steam's own library lists exist here
		int r, found = 0, probed = 0;
		for (i = 0; (r = Sys_SteamVdfPath(i, path, sizeof(path))) >= 0; i++)
		{
			vfsfile_t *vf;
			if (!r)
				continue;
			probed++;
			if ((vf = VFSOS_Open(path, "rb")))
			{
				VFS_CLOSE(vf);
				Con_Printf("  ^2found^7     %s\n", path);
				found++;
			}
		}
		Con_Printf("  %i of %i libraryfolders.vdf locations exist\n", found, probed);
	}
#endif

	Con_Printf("^2%s^7 (what those roots are searched FOR):\n", FS_ADDONS_FILE);
	file = FS_LoadMallocFile(FS_ADDONS_FILE, NULL);
	if (!file)
	{
		Con_Printf("  ^h(none)\n");
		return;
	}
	for (line = file; line && *line; line = nl)
	{
		nl = strchr(line, '\n');
		if (nl)
			*nl++ = 0;
		while (*line == ' ' || *line == '\t' || *line == '\r')
			line++;
		for (e = line + strlen(line); e > line && (e[-1]==' '||e[-1]=='\t'||e[-1]=='\r'); )
			*--e = 0;
		if (!*line || *line == '#' || (line[0]=='/' && line[1]=='/'))
			continue;
		if (!FS_Addon_ResolveEx(line, resolved, sizeof(resolved), true))
			Con_Printf("  ^1NOT FOUND^7 %s\n", line);
		else if (Sys_EnumerateFiles(resolved, "*", FS_DirDoesHaveGame, NULL, NULL))
			Con_Printf("  ^1EMPTY^7     %s  ^h-> %s\n", line, resolved);
		else
			Con_Printf("  ^2ok^7        %s  ^h-> %s\n", line, resolved);
	}
	BZ_Free(file);
	Con_Printf("a ^1NOT FOUND^7 line means the engine cannot see that Steam game.  Fix it with\n"
			   "  ^2fs_steamlibs add D:\\SteamLibrary^7      (the folder containing steamapps)\n"
			   "or by replacing the steam: line in %s with the game's absolute path.\n", FS_ADDONS_FILE);
}
#endif

//nettest (P8): true if `name`'s highest-priority instance lives in a low-priority
//fs_load ADDON dir.  Lets the startup config-exec SKIP a foreign config.cfg/autoexec.cfg
//that a mounted game (valve/cstrike/cod) ships when the mod itself has none — which would
//otherwise spam "Unknown command" and clobber the user's binds/cvars.
qboolean FS_FileIsAddonOnly(const char *name)
{
	flocation_t loc;
	memset(&loc, 0, sizeof(loc));
	FS_FLocateFile(name, FSLF_IFFOUND, &loc);
	return (loc.search && (loc.search->flags & (SPF_ADDON|SPF_TEMPORARY)));	//FTESurf P1972: the files exec skips
}

void COM_InitFilesystem (void)
{
	int		i;


	FS_RegisterDefaultFileSystems();

	Cmd_AddCommand("fs_restart", FS_ReloadPackFiles_f);
	Cmd_AddCommandD("fs_changegame", FS_ChangeGame_f, "Switch between different manifests (or registered games)");
	Cmd_AddCommandD("fs_changemod", FS_ChangeMod_f, "Provides the backend functionality of a transient online installer. Eg, for quaddicted's map/mod database.");
	Cmd_AddCommand("fs_showmanifest", FS_ShowManifest_f);
	Cmd_AddCommand ("fs_flush", COM_RefreshFSCache_f);
	Cmd_AddCommandD("fs_load",    FS_Load_f,    "Add another game's maps and content. Use: <steam:Game/dir or folder path>. Remembered next launch.");
#ifndef SERVERONLY
	Cmd_AddCommandD("fs_knife_mount", FS_KnifeMount_f, "Request the one installed CS:GO Legacy pack for local viewmodels this session. No paths/arguments; no mount-list write.");
	Cvar_Register(&fs_knife_texture, "Filesystem");
	Cvar_Register(&fs_legacy_viewmodels, "Filesystem");
	Cvar_Register(&fs_portal_mounts, "Filesystem");
	Cmd_AddCommandD("fs_portal_mount", FS_PortalMount_f, "Mount installed Portal weapon assets for this session.");
	Cmd_AddCommandD("fs_portal2_mount", FS_PortalMount_f, "Mount installed Portal 2 weapon assets for this session.");
	Cmd_AddCommandD("fs_css_weapon_mount", FS_CSSWeaponMount_f, "Request the installed Steam CS:S asset pack for this session. No paths/arguments, downloads, or saved mounts.");
	Cvar_Register(&fs_css_weapon_assets, "Filesystem");
	Cmd_AddCommandD("fs_rocket_mount", FS_RocketMount_f, "Mount the rocket launcher's models and sounds from installed Steam Quake and its remaster for this session. No arguments or saved mounts.");
	Cmd_AddCommandD("fs_rocket_tf2_mount", FS_RocketMount_f, "Mount installed Team Fortress 2's packs for the rocket launcher's TF2 look, this session. No arguments or saved mounts.");
	Cvar_Register(&fs_rocket_assets, "Filesystem");
#endif
	Cmd_AddCommandD("fs_unload",  FS_Unload_f,  "Remove a game you added with fs_load. Use: <game>.");
	Cmd_AddCommandD("fs_loadlist",FS_LoadList_f, "List the games you added with fs_load.");
#ifdef FTESURF_STEAMLIBS
	Cmd_AddCommandD("fs_steamlibs",FS_SteamLibs_f, "Show where your Steam games were found. 'add <path>' adds a Steam library folder, 'remove <path>' removes one.");
#endif
	Cmd_AddCommandD("fs_cache_info", FS_Cache_Info_f, "Show how much disk space the content cache uses.");
	Cmd_AddCommandD("fs_cache_clear",FS_Cache_Clear_f, "Empty the content cache. Optional map name: <map> clears just that map.");
	Cmd_AddCommandD("fs_indexmaps",FS_IndexMaps_f, "Rebuild the list of maps shown in the create-server menu.");
	Cmd_AddCommandD("fs_useaddons",FS_UseAddons_f, "Load the given game's content on demand so its maps can start. Use: <game>.");
	Cmd_AddCommandAD("dir", COM_Dir_f,			FS_ArbitraryFile_c, "Displays filesystem listings. Accepts wildcards."); //q3 like
	Cmd_AddCommandAD("ls", COM_Dir_f,			FS_ArbitraryFile_c, "Displays filesystem listings. Accepts wildcards."); //q3 like
	Cmd_AddCommandD("path", COM_Path_f,			"prints a list of current search paths.");
	Cmd_AddCommandAD("flocate", COM_Locate_f,	FS_ArbitraryFile_c, "Searches for a named file, and displays where it can be found in the OS's filesystem");	//prints the pak or whatever where this file can be found.
	Cmd_AddCommandAD("which", COM_Locate_f,	FS_ArbitraryFile_c, "Searches for a named file, and displays where it can be found in the OS's filesystem");	//prints the pak or whatever where this file can be found.

	Cmd_AddCommandAD("fs_hash", COM_CalcHash_f,	FS_ArbitraryFile_c, "Computes a hash of the specified file.");
	Cmd_AddCommandD("fs_tas_lookup", FS_TASLookup_f, "Operator-only native lookup component; requires -tas-vfs-probe. Not a canonical-world witness.");
	Cmd_AddCommandD("fs_tas_export", FS_TASExport_f, "Operator-only native namespace/export component into fresh private data/tasnative output. Not a canonical-world witness.");
	Cmd_AddCommandD("fs_tas_measure", FS_TASExport_f, "Operator-only diagnostic native reported lengths, no body copies/hashes or export/authority. Requires -tas-vfs-probe.");
	Cmd_AddCommandD("fs_tas_profile_export", FS_TASExport_f, "Bounded operator profile preparation, not replay-job export or authority. Requires -tas-vfs-profile-prepare and -tas-vfs-probe.");
	Cmd_AddCommandD("fs_tas_begin", FS_TASBegin_f, "Operator-only finite-root policy component marker; requires -tas-vfs-world.");

#ifdef HAVE_DBUS
	Cmd_AddCommandD("sys_openfile", FS_OpenFilePicker_f,	"Select a file to open/install/etc.");
#endif

//
// -basedir <path>
// Overrides the system supplied base directory (under id1)
//
	i = COM_CheckParm ("-basedir");
	if (i && i < com_argc-1)
		strcpy (com_gamepath, com_argv[i+1]);
	else
		strcpy (com_gamepath, host_parms.basedir);

	FS_CleanDir(com_gamepath, sizeof(com_gamepath));


	Cvar_Register(&cfg_reload_on_gamedir, "Filesystem");
	Cvar_Register(&dpcompat_ignoremodificationtimes, "Filesystem");
	Cvar_Register(&com_fs_cache, "Filesystem");
	Cvar_Register(&fs_lazyaddons, "Filesystem");	//nettest (P25)
	Cvar_Register(&fs_automount, "Filesystem");		//ftesurf (P175)
	Cvar_Register(&fs_autounmount, "Filesystem");	//ftesurf (P183)
	Cvar_Register(&fs_assetcache, "Filesystem");	//ftesurf (P186)
	Cvar_Register(&fs_automount_state, "Filesystem");	//ftesurf (P231)
	Cvar_Register(&fs_automount_spec, "Filesystem");	//ftesurf (P231)
	Cvar_Register(&fs_hl2_fallback, "Filesystem");
	Cvar_Register(&fs_hl2_provider, "Filesystem");
	Cvar_Register(&fs_addons_missing, "Filesystem");	//FTESurf Patch 1382
	Cvar_Register(&fs_steamlibs_note, "Filesystem");	//FTESurf Patch 1636
	Cvar_Register(&fs_loadstats, "Filesystem");		//ftesurf (P180)
	Cvar_Register(&fs_maploadhash, "Filesystem");	//ftesurf (P180)
	Cvar_Register(&fs_mapmaterials, "Filesystem");	//ftesurf (P765)
	Cvar_Register(&fs_hdmodels, "Filesystem");	//nettest: Half-Life HD model pack preference
	Cvar_Register(&fs_sourceloose, "Filesystem");	//FTESurf Patch 875
	Cvar_Register(&fs_standins, "Filesystem");		//FTESurf Patch 889
	Cvar_Register(&fs_cssauto, "Filesystem");		//FTESurf Patch 1925
	Cvar_Register(&fs_hidesyspaths, "Filesystem");
	Cvar_Register(&fs_gamename, "Filesystem");
#ifdef PACKAGEMANAGER
	Cvar_Register(&pkg_autoupdate, "Filesystem");
#endif
	Cvar_Register(&com_protocolname, "Server Info");
	Cvar_Register(&com_protocolversion, "Server Info");
	Cvar_Register(&fs_game, "Filesystem");
	Cvar_Register(&fs_gamepath, "Filesystem");
	Cvar_Register(&fs_basepath, "Filesystem");
	Cvar_Register(&fs_homepath, "Filesystem");
	Cvar_Register(&fs_dlURL,	"Filesystem");
	Cvar_Register(&cl_download_mapsrc,	"Filesystem");

	COM_InitHomedir(NULL);

	fs_readonly = COM_CheckParm("-readonly");
	if (COM_CheckParm("-allowfileuri") || COM_CheckParm("-allowfileurl"))
	{
		fs_allowfileuri = (searchpath_t*)Z_Malloc (sizeof(searchpath_t));
		fs_allowfileuri->handle = VFSOS_OpenPath(NULL, NULL, "", "", "");
	}

	fs_thread_mutex = Sys_CreateMutex();
	fs_hv_mutex = Sys_CreateMutex();	//ftesurf (P186): its own, not fs_thread_mutex -- FS_Cache_Note runs inside FS_FLocateFile, which is called with fs_thread_mutex already held in places
}





//this is at the bottom of the file to ensure these globals are not used elsewhere
/*extern searchpathfuncs_t *(QDECL VFSOS_OpenPath) (vfsfile_t *file, searchpathfuncs_t *parent, const char *filename, const char *desc, const char *prefix);
#if 1//def AVAIL_ZLIB
extern searchpathfuncs_t *(QDECL FSZIP_LoadArchive) (vfsfile_t *packhandle, searchpathfuncs_t *parent, const char *filename, const char *desc, const char *prefix);
#endif
extern searchpathfuncs_t *(QDECL FSPAK_LoadArchive) (vfsfile_t *packhandle, searchpathfuncs_t *parent, const char *filename, const char *desc, const char *prefix);
#ifdef PACKAGE_DOOMWAD
extern searchpathfuncs_t *(QDECL FSDWD_LoadArchive) (vfsfile_t *packhandle, searchpathfuncs_t *parent, const char *filename, const char *desc, const char *prefix);
#endif*/
void FS_RegisterDefaultFileSystems(void)
{	//packages listed last will be scanned for last (and thus be favoured when searching for game files)
#ifdef PACKAGE_DOOMWAD
	FS_RegisterFileSystemType(NULL, "wad", FSDWD_LoadArchive, true);
#endif
#ifdef PACKAGE_DZIP
	FS_RegisterFileSystemType(NULL, "dz", FSDZ_LoadArchive, false);
#endif
#ifdef PACKAGE_Q1PAK
	FS_RegisterFileSystemType(NULL, "pak", FSPAK_LoadArchive, true);
#if !defined(_WIN32) && !defined(ANDROID)
	/*for systems that have case sensitive paths, also include *.PAK */
	FS_RegisterFileSystemType(NULL, "PAK", FSPAK_LoadArchive, true);
#endif
#endif
#ifdef PACKAGE_PK3
	FS_RegisterFileSystemType(NULL, "pk3", FSZIP_LoadArchive, true);	//quake3's extension for zips
	FS_RegisterFileSystemType(NULL, "pk4", FSZIP_LoadArchive, true);	//quake4's extension for zips...
#ifdef Q2CLIENT
	FS_RegisterFileSystemType(NULL, "pkz", FSZIP_LoadArchive, true);	//q2pro uses a different extension
	FS_RegisterFileSystemType(NULL, "pkx", FSZIP_LoadArchive, true);	//q2xp naturally uses a different extension too... you'll be glad to know that yq2 uses pk3 instead. yay consistency - every engine uses something different!
#endif
	FS_RegisterFileSystemType(NULL, "iwd", FSZIP_LoadArchive, true);	//cod2's variation.
	FS_RegisterFileSystemType(NULL, "apk", FSZIP_LoadArchive, false);	//android package
	FS_RegisterFileSystemType(NULL, "zip", FSZIP_LoadArchive, false);	//regular zip file (don't automatically read from these, because it gets messy)
	FS_RegisterFileSystemType(NULL, "kpf", FSZIP_LoadArchive, true);	//regular zip file (don't automatically read from these, because it gets messy)
	FS_RegisterFileSystemType(NULL, "exe", FSZIP_LoadArchive, false);	//for self-extracting zips.
	FS_RegisterFileSystemType(NULL, "dll", FSZIP_LoadArchive, false);	//for plugin metas / self-extracting zips.
	FS_RegisterFileSystemType(NULL, "so", FSZIP_LoadArchive, false);	//for plugin metas / self-extracting zips.
#endif
	FS_RegisterFileSystemType(NULL, "pk3dir", VFSOS_OpenPath, true);	//used for git repos or whatever, to make packaging easier
}

#ifdef HAVE_DBUS
//I'm adding this code primarily for the flatpak builds. this means cmake only, and only when cmake detects the libs. we can also get away with statically linking the dbus lib too, so no dlopen mess, and its only linked in client builds.
#include <dbus/dbus.h>
struct openfile_s
{
	DBusConnection *conn;
	char *replypath;
};
static void FS_DBus_Poll(int iarg, void *vctx)
{	//kept ticking over via timers so we don't stall completely
	struct openfile_s *ctx = vctx;
	DBusMessage *msg;
	DBusMessageIter args, opts, dict, var, uris;
	const char *msgpath;
	qboolean connected;

	connected = dbus_connection_read_write(ctx->conn, 0);
	msg = dbus_connection_pop_message(ctx->conn);

	if (msg)
	{	//something came back!
		msgpath = dbus_message_get_path(msg);
		if (dbus_message_is_signal(msg, "org.freedesktop.portal.Request", "Response") &&
			msgpath && !strcmp(msgpath, ctx->replypath))
		{	//okay, this is the one we're interested in.
			if (dbus_message_iter_init(msg, &args) && dbus_message_iter_get_arg_type(&args) == DBUS_TYPE_UINT32)
			{
				//dbus_message_iter_get_basic(&dict, &response); //0 for success, 1 for user cancel, 2 for error.
				if (dbus_message_iter_next(&args) && dbus_message_iter_get_arg_type(&args) == DBUS_TYPE_ARRAY)
				{
					dbus_message_iter_recurse(&args, &opts);
					for (; dbus_message_iter_get_arg_type(&opts) == DBUS_TYPE_DICT_ENTRY; dbus_message_iter_next(&opts))
					{
						dbus_message_iter_recurse(&opts, &dict);
						if (dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_STRING)
						{
							const char *optname;
							dbus_message_iter_get_basic(&dict, &optname);
							if (dbus_message_iter_next(&dict) && dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_VARIANT)
							{
								dbus_message_iter_recurse(&dict, &var);
								//if (!strcmp(optname, "choices")) //array of string pairs
								//if (!strcmp(optname, "currentfilter"))
								if (!strcmp(optname, "uris") && dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_ARRAY)
								{
									dbus_message_iter_recurse(&var, &uris);
									for (; dbus_message_iter_get_arg_type(&uris) == DBUS_TYPE_STRING; dbus_message_iter_next(&uris))
									{
										char fullname[MAX_OSPATH];
										vfsfile_t *f;
										const char *filename;
										dbus_message_iter_get_basic(&uris, &filename);
										if (Sys_ResolveFileURL(filename, strlen(filename), fullname, sizeof(fullname)))
										{
											f = VFSOS_Open(fullname, "rb");
											if (f)
											{
//												filename = COM_SkipPath(filename);
												Host_RunFile(filename,strlen(filename), f);
											}
										}
									}
								}
							}
						}
					}
				}
			}
			dbus_message_unref(msg);
			goto done;
		}
		dbus_message_unref(msg);
	}

	if (connected)
	{
		Cmd_AddTimer(0.2, FS_DBus_Poll, 0, ctx, sizeof(*ctx));
		return;
	}
done:
	dbus_connection_close(ctx->conn);
	dbus_connection_unref(ctx->conn);
	Z_Free(ctx->replypath);
}
void FS_OpenFilePicker_f(void)
{
	const char *parentwindow = "";
	const char *title = "All Files";
	const char *replypath;
	DBusMessage *msg = NULL;
	DBusMessageIter args, opts;
	struct openfile_s ctx = {NULL, NULL};
	DBusError err;
	DBusPendingCall *pending = NULL;

	if (FS_RefuseInsecure())
		return;

	dbus_error_init(&err);
	ctx.conn = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
	if (!ctx.conn || dbus_error_is_set(&err))
		goto done;
	if (!dbus_bus_register(ctx.conn, &err))
		goto done;

	msg = dbus_message_new_method_call("org.freedesktop.portal.Desktop",
				"/org/freedesktop/portal/desktop",
				"org.freedesktop.portal.FileChooser", "OpenFile");
	if (!msg)
		goto done;
	dbus_message_iter_init_append(msg, &args);
	if (!dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &parentwindow) ||
		!dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &title) ||
		!dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "{sv}", &opts))
		goto done;
	if (!dbus_message_iter_close_container(&args, &opts))
		goto done;

	dbus_bus_add_match(ctx.conn, "type='signal',interface='org.freedesktop.portal.Request',member='Response'", &err);
	if (dbus_error_is_set(&err))
		goto done;
	if (!dbus_connection_send_with_reply(ctx.conn, msg, &pending, -1) || !pending)
		goto done;
	dbus_message_unref(msg);
	msg = NULL;
	dbus_connection_flush(ctx.conn);
	dbus_pending_call_block(pending);
	msg = dbus_pending_call_steal_reply(pending);
	if (msg)
	if (dbus_message_get_type(msg) == DBUS_MESSAGE_TYPE_METHOD_RETURN)
	if (dbus_message_iter_init(msg, &args))
	if (dbus_message_iter_get_arg_type(&args) == DBUS_TYPE_OBJECT_PATH)
	{
		dbus_message_iter_get_basic(&args, &replypath);
		ctx.replypath = Z_StrDup(replypath);
	}

done:
	if (msg)
		dbus_message_unref(msg);
	if (pending)
		dbus_pending_call_unref(pending);
	if (dbus_error_is_set(&err))
		dbus_error_free(&err);
	if (ctx.replypath)
	{
		Cmd_AddTimer(0.2, FS_DBus_Poll, 0, &ctx, sizeof(ctx));
		return;
	}
	if (ctx.conn)
	{
		dbus_connection_close(ctx.conn);
		dbus_connection_unref(ctx.conn);
	}
}
#endif

/*
  FTESurf Patch 1739: the Steam CLIENT's own folder -- where appcache/librarycache keeps each game's art -- for the
  menu's mount-game icons (pr_menu.c PF_m_steam_libraryimage).  Not a search path: that art is read straight off
  the disk, decoded into one named texture, and never enters the VFS or its content checks.  The candidates are
  Sys_SteamVdfPath's homes; Windows asks the registry as Sys_SteamHasFile does.
*/
qboolean FS_SteamClientRoot(char *out, size_t outsize)
{
#if defined(_WIN32) && !defined(WINRT) && !defined(_XBOX)
	static const struct {HKEY hive; const wchar_t *value; DWORD extra;} keys[] = {
		{HKEY_CURRENT_USER, L"SteamPath", 0},
		{HKEY_LOCAL_MACHINE, L"InstallPath", KEY_WOW64_32KEY},
	};
	HKEY key;
	DWORD len, type;
	wchar_t wide[MAX_OSPATH];
	size_t i;
	for (i = 0; i < countof(keys); i++)
	{
		key = NULL;
		if (RegOpenKeyExW(keys[i].hive, L"SOFTWARE\\Valve\\Steam", 0, KEY_QUERY_VALUE|keys[i].extra, &key) != ERROR_SUCCESS)
			continue;
		len = sizeof(wide) - sizeof(wchar_t);
		if (RegQueryValueExW(key, keys[i].value, NULL, &type, (LPBYTE)wide, &len) == ERROR_SUCCESS && type == REG_SZ && len)
		{
			wide[len / sizeof(wchar_t)] = 0;    //a REG_SZ need not be terminated
			narrowen(out, outsize, wide);       //paths are UTF-8 here (Sys_SteamDirsWithFile does the same)
			if (*out)
			{
				RegCloseKey(key);
				return true;
			}
		}
		RegCloseKey(key);                       //an empty SteamPath falls back to InstallPath
	}
	return false;
#elif (defined(__linux__) || defined(__unix__) || defined(__apple__)) && !defined(ANDROID)
	static const char *homes[] = {
		".steam/steam", ".local/share/Steam", ".steam/root", ".var/app/com.valvesoftware.Steam/.local/share/Steam",
		"snap/steam/common/.local/share/Steam", "snap/steam/common/.steam/steam", ".steam/debian-installation",
		"Library/Application Support/Steam",
	};
	const char *home = getenv("HOME"), *xdg = getenv("XDG_DATA_HOME");
	char probe[MAX_OSPATH];
	struct stat st;
	size_t i;
	for (i = 0; i <= countof(homes); i++)
	{
		if (i < countof(homes))
		{
			if (!home || !*home)
				continue;
			Q_snprintfz(out, outsize, "%s/%s", home, homes[i]);
		}
		else
		{
			if (!xdg || !*xdg)
				continue;
			Q_snprintfz(out, outsize, "%s/Steam", xdg);
		}
		Q_snprintfz(probe, sizeof(probe), "%s/appcache/librarycache", out);
		if (stat(probe, &st) == 0 && S_ISDIR(st.st_mode))
			return true;
	}
	return false;
#else
	return false;
#endif
}
