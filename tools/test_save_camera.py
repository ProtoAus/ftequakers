#!/usr/bin/env python3
"""Act the snapshot camera path against a synthetic disjoint PVS, no map or client needed."""
from pathlib import Path
import subprocess
import tempfile

from test_sourcepractice_predictreset import function

HARNESS = r'''
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#define SV_PVS_CAMERAS 5
#define EDICT_NUM_UB(p,i) (i)
#define PROG_TO_EDICT(p,i) (i)
#define VectorAdd(a,b,d) do {for (int k=0;k<3;k++) (d)[k]=(a)[k]+(b)[k];} while(0)
#define VectorCopy(a,b) memcpy(b,a,sizeof(vec3_t))
#define VectorEquals(a,b) ((a)[0]==(b)[0] && (a)[1]==(b)[1] && (a)[2]==(b)[2])
typedef float vec3_t[3], pvec3_t[3];
vec3_t vec3_origin;
typedef struct { vec3_t _vector; } eval_t;
int ev_vector, evalc_sl_pvs_eye;
typedef struct {vec3_t origin,view_ofs;} vars;
typedef struct {struct edict *view2;} xvars;
typedef struct edict {vars *v; xvars *xv; eval_t *eye;} edict_t, wedict_t;
typedef struct seat {struct seat *controlled; edict_t *edict, *viewent, *spec_track; int spectator;} client_t;
typedef struct {int area[SV_PVS_CAMERAS+1], numents, pvs; edict_t *ent[SV_PVS_CAMERAS]; vec3_t org[SV_PVS_CAMERAS];} pvscamera_t;
static eval_t *field(void *p, edict_t *e, const char *name,int type,int *cache) {
 assert(!strcmp(name,"rec_sl_pvs_eye")); return e->eye;
}
struct {eval_t *(*GetEdictFieldValue)(void*,edict_t*,const char*,int,int*);} api={field}, *svprogfuncs=&api;
struct {int ival;} sv_nopvs,sv_portalpvs;
static int cluster(void *m,const vec3_t v,int *area) {assert(isfinite(v[0]));return *area=(int)v[0];}
static void merge(void *m,const vec3_t v,int *pvs,int add) {
 assert(v[0]>=0 && v[0]<30); *pvs=(add ? *pvs : 0)|(1<<(int)v[0]);
}
struct model {struct {int (*ClusterForPoint)(void*,const vec3_t,int*); void (*FatPVS)(void*,const vec3_t,int*,int);} funcs;} world={{cluster,merge}};
struct {struct {struct model *worldmodel;} world; int skyroom_pos_known; vec3_t skyroom_pos;} sv={{&world},1,{3}};
static void SV_AddPortalCameras(pvscamera_t *camera,wedict_t *viewer);
__PRODUCTION__
static void SV_AddPortalCameras(pvscamera_t *camera,wedict_t *viewer) {
 for (int i=0;i<sv_portalpvs.ival && camera->numents<SV_PVS_CAMERAS;i++) {
  vec3_t v={4+i}; SV_AddCameraEntity(camera,NULL,v);
 }
}
int main(void) {
 vars here={{1},{0,0,64}}, there={{2},{0}};
 edict_t view2={.v=&there}; xvars x={&view2};
 eval_t save={{6,0,47}}; edict_t player={&here,&x,NULL}; client_t c={.edict=&player}; pvscamera_t cams;
 sv_portalpvs.ival=1;
 #define CHECK(bits,n) do {SV_Snapshot_SetupPVS(&c,&cams);assert(cams.pvs==(bits) && cams.numents==(n));} while(0)
 CHECK(30,4); /* pre-patch QC: primary, view2, skyroom and portal, but no remote brush */
 player.eye=&save; CHECK(94,5); assert(cams.org[4][2]==47 && cams.area[0]==5);
 save._vector[0]=7; CHECK(158,5); /* cursor change evicts the old destination */
 c.spectator=1; CHECK(30,4); c.spectator=0;
 sv_portalpvs.ival=2; CHECK(62,5); /* portals win when full */
 sv_portalpvs.ival=1; save._vector[0]=-1; CHECK(30,4);
 save._vector[0]=NAN; CHECK(30,4);
 memset(&save,0,sizeof(save)); CHECK(30,4);
 save._vector[0]=1; save._vector[2]=64; CHECK(30,4);
 puts("PASS save cursor, stance, view2, skyroom/portal precedence, spectator, missing/invalid/duplicate eye");
}
'''

if __name__ == '__main__':
    server = Path(__file__).resolve().parents[1] / 'engine/server'
    source = (server / 'sv_ents.c').read_text()
    code = '\n'.join(function(source, name) for name in (
        'void SV_AddCameraEntity(', 'static void SV_AddSaveCamera(', 'void SV_Snapshot_SetupPVS('))
    with tempfile.TemporaryDirectory() as work:
        exe = Path(work) / 'save_camera'
        subprocess.run(['cc', '-std=c11', '-Wall', '-Werror', '-x', 'c', '-', '-o', exe],
                       text=True, input=HARNESS.replace('__PRODUCTION__', code), check=True)
        subprocess.run([exe], check=True)
