#!/usr/bin/env python3
"""Run the actual non-pure file search against synthetic mounts. No game data."""
import os
from pathlib import Path
import subprocess
import tempfile

src = (Path(__file__).resolve().parents[1] / 'engine/common/fs.c').read_text()


def definition(sig):
    pos = src.index(sig + '\n{')
    return src[pos:src.index('\n}', pos) + 2] + '\n'


preamble = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#define Q_strncasecmp strncasecmp
#define MAX_OSPATH 120
#define FS_GAMECACHE 1
#define true 1
#define false 0
#define Con_DPrintf(...) ((void)0)
typedef int qboolean;
enum { SPF_ADDON=1, SPF_EXPLICIT=2, SPF_TEMPORARY=4, SPF_BASEPATH=8, SPF_UNTRUSTED=16 };
enum { FSLF_SECUREONLY=1, FSLF_IGNOREBASEDEPTH=2, FSLF_DEPTH_INEXPLICIT=4, FSLF_DONTREFERENCE=8 };
enum { FF_FOUND=1 };
struct sp;
typedef struct { struct sp *search; int len; } flocation_t;
typedef struct handle { int (*FindFile)(struct handle *,flocation_t *,const char *,void *); int len; } handle;
typedef struct sp { struct sp *next; int flags; char logicalpath[MAX_OSPATH]; handle *handle; } searchpath_t;
static int find(handle *h, flocation_t *loc, const char *name, void *hash) {
    if ((hash && hash!=h) || !h->len) return 0;
    loc->len=h->len; return FF_FOUND;
}
static int FS_SystemPath(const char *name,int type,char *dest,int size){
    assert(type==FS_GAMECACHE && !*name); return snprintf(dest,size,"/cache/")<size;
}
static int fs_finds,fs_puremode,fs_referencetype=32;
static const char fs_boxfirst[]="/preferred",fs_boxsecond[]="/second";
static const char *preferhint="";
static searchpath_t *com_searchpaths, *com_purepaths;
'''
start = src.index('int base = depth;', src.index('static int FS_FLocateFilePurpose('))
end = src.index('\n\t}\nfail:', start)
subject = preamble + definition('static qboolean FS_Addon_IsFamily(const searchpath_t *sp, const char *syspath, size_t len)')
subject += definition('static qboolean FS_Cache_IsOurDir(const char *syspath)')
subject += definition('static qboolean FS_IsPortalCubeFile(const char *filename)')
subject += r'''
static int choose(const char *filename,flocation_t *loc,int lflags,void *pf){
    searchpath_t *search; int depth=0,found=0;
''' + src[start:end] + r'''
    return depth;
}
int main(void){
    const char *model="models/props/metal_box.phy";
    handle first={find,20}, second={find,18};
    searchpath_t pack={NULL,3,"/preferred/pak",&second}, hit={&pack,3,"/second/pak",&first};
    com_searchpaths=&hit;
    flocation_t loc={0};
    assert(choose(model,&loc,0,&first)==2 && loc.search==&pack && loc.len==18);
    assert(pack.flags==35 && hit.flags==3);
    pack.flags=3;
    strcpy(hit.logicalpath,"/cache/oldpack");
    assert(choose(model,&loc,8,&first)==2 && loc.search==&pack && loc.len==18);
    assert(choose("materials/models/props/metal_box.vmt",&loc,8,&first)==2 && loc.search==&pack);
    assert(choose("materials/models/props/METAL_BOX.vtf",&loc,8,&first)==2 && loc.search==&pack);
    assert(choose("materials/models/props/metal_box_skin001.vmt",&loc,8,&first)==2 && loc.search==&pack);
    assert(choose("materials/models/props/metal_box_normal.vtf",&loc,8,&first)==2 && loc.search==&pack);
    assert(choose("materials/models/props/metal_box2.vmt",&loc,8,&first)==1 && loc.search==&hit);
    assert(choose("materials/models/props/metal_box_skin/other.vtf",&loc,8,&first)==1 && loc.search==&hit);
    assert(pack.flags==3 && hit.flags==3);
    assert(choose("models/props/metal_box2.phy",&loc,0,&first)==1 && loc.search==&hit);
    com_purepaths=&hit;
    assert(choose(model,&loc,0,&first)==1 && loc.search==&hit);
    com_purepaths=NULL;
    second.len=0;
    assert(choose(model,&loc,0,&first)==1 && loc.len==20 && loc.search==&hit);
    second.len=18;
    strcpy(hit.logicalpath,"/cache_backup/foo");
    assert(choose(model,&loc,0,&first)==1 && loc.search==&hit);
    hit.flags=2; strcpy(hit.logicalpath,"/second/mod");
    assert(choose(model,&loc,0,&first)==1 && loc.search==&hit);
    puts("PASS cube priority, hash, depth, flags, retained cache, pure, absent, sibling, mod");
}
'''
with tempfile.TemporaryDirectory() as temp:
    exe = Path(temp) / 'search'
    subprocess.run([os.getenv('CC', 'cc'), '-std=c99', '-Wall', '-Werror', '-x', 'c', '-', '-o', exe],
                   input=subject, text=True, check=True)
    subprocess.run([exe], check=True)
