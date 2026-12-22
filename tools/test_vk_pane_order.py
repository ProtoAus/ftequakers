"""P2587: exercise the actual Vulkan view-local pane planner with lazy alias batches."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

vk = Path(__file__).resolve().parents[1] / 'engine/vk'
program = r'''
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define IS_NAN(x) (!isfinite(x))
#define RF_WEAPONMODEL 1
#define RF_DEPTHHACK 2
#define BEF_FORCENODEPTH 4
#define SHADER_HASREFLECT 1
#define SHADER_HASREFRACT 2
#define SHADER_HASRIPPLEMAP 4
#define SHADER_HASPORTAL 8
#define SHADER_SKY 16
enum { SHADER_SORT_SEETHROUGH, BLEND, ADD, SHADER_SORT_NEAREST, END };
enum { BEM_STANDARD, mod_brush, mod_alias, T_GEN_CURRENTRENDER };
typedef bool qboolean;
typedef struct { int ival; } cvar_t;
cvar_t r_nearestsort = {1};
typedef struct { int type; float mins[3], maxs[3]; } model_t;
typedef struct { model_t *model; int flags; float matrix[16]; } entity_t;
static entity_t r_worldentity;
typedef struct shader_s {
    unsigned flags; struct shader_s *remapto; int numpasses;
    struct { int texgen; } passes[1];
} shader_t;
typedef struct batch_s {
    struct batch_s *next;
    unsigned flags, meshes, firstmesh;
    entity_t *ent; shader_t *shader;
    void (*buildmeshes)(struct batch_s *b);
    struct { struct { unsigned short surfrefs[1]; } alias; } user;
} batch_t;
static struct { int mode; } shaderstate;
static struct { int recurse, capturekind; } r_refdef;
static float r_origin[3], vpn[3] = {1};
static void VKBE_EntityMatrices(const entity_t *e, const model_t *m, float *out, float *mvp)
{
    assert(m == e->model); (void)mvp; memcpy(out, e->matrix, sizeof(e->matrix));
}
static void R_GAlias_DrawBatch(batch_t *b) { (void)b; abort(); } // planning must not build a shared mesh
static unsigned allocs;
static void *BZ_Malloc(size_t bytes) { ++allocs; void *p=malloc(bytes); assert(p); memset(p,0xcd,bytes); return p; }
static void BZ_Free(void *p) { assert(allocs); --allocs; free(p); }
#include "vk_pane_order.h"

static shader_t pane = {0, &pane, 1, {{T_GEN_CURRENTRENDER}}}, other = {0, &other, 1, {{0}}};
static batch_t make(entity_t *ent, shader_t *shader, int index, batch_t *next)
{
    batch_t b = {0}; b.ent=ent; b.shader=shader; b.meshes=1; b.next=next;
    b.user.alias.surfrefs[0]=index; b.buildmeshes=R_GAlias_DrawBatch;
    return b;
}
int main(void)
{
    model_t model = {.type=mod_alias}, brush = {.type=mod_brush};
    entity_t a={.model=&model}, b=a, weapon=a, wall={.model=&brush};
    weapon.flags=RF_WEAPONMODEL;
    batch_t late=make(&weapon,&pane,0,NULL), far=make(&b,&pane,1,&late);
    batch_t flat=make(&wall,&pane,0,&far), near=make(&a,&pane,6,&flat), first=make(&a,&pane,2,&near);
    batch_t before=make(&a,&other,0,NULL), middle=make(&a,&other,3,&before), last=make(&a,&other,8,&middle);
    batch_t atop=make(&a,&other,7,NULL), btop=make(&b,&other,2,&atop);
    batch_t *lists[END]={NULL,&last,&btop,&first}, **v[END]={0}, **child[END]={0};
    a.matrix[12]=24; a.matrix[4]=-2; b.matrix[12]=20; model.mins[1]=2; model.maxs[1]=6;
    // Rotated and scaled bounds put a closer than b despite its farther origin.
    assert(VKBE_PaneDepth(&a)==16 && VKBE_PaneDepth(&b)==20);
    a.matrix[4]=NAN; assert(VKBE_PaneDepth(&a)==0); a.matrix[4]=-2;
    assert(!VKBE_PaneOrder(lists, BLEND, SHADER_SORT_NEAREST, v));
    r_nearestsort.ival=0; assert(!VKBE_PaneOrder(lists, BLEND, END, v)); r_nearestsort.ival=1;
    shaderstate.mode=1; assert(!VKBE_PaneOrder(lists, BLEND, END, v)); shaderstate.mode=BEM_STANDARD;
    pane.flags=SHADER_HASPORTAL; assert(!VKBE_PaneOrder(lists, BLEND, END, v)); pane.flags=0;
    assert(!allocs && !v[BLEND] && !v[ADD] && !v[SHADER_SORT_NEAREST]);
    batch_t **storage=VKBE_PaneOrder(lists,BLEND,END,v);
    batch_t *expected[]={&flat,&far,&btop,&first,&middle,&near,&atop,&last,&late,NULL};
    assert(storage && !v[0] && v[BLEND][0]==&before && !v[BLEND][1] && !v[ADD][0]);
    assert(!memcmp(v[SHADER_SORT_NEAREST],expected,sizeof(expected)));
    // A capture suppresses only sorted model panes, never the normal overlays.
    r_refdef.recurse=r_refdef.capturekind=1;
    batch_t **nested=VKBE_PaneOrder(lists,BLEND,END,child), **q=child[SHADER_SORT_NEAREST];
    assert(nested && !child[BLEND] && !child[ADD] && q[0]==&flat && q[1]==&late && !q[2]);
    BZ_Free(nested); assert(!memcmp(v[SHADER_SORT_NEAREST],expected,sizeof(expected)));
    assert(lists[BLEND]==&last && last.next==&middle && middle.next==&before && btop.next==&atop && first.next==&near);
    BZ_Free(storage); assert(!allocs);
    r_refdef.capturekind=0; // portal, not a water capture
    storage=VKBE_PaneOrder(lists,SHADER_SORT_NEAREST,END,child); q=child[SHADER_SORT_NEAREST];
    assert(storage && q[0]==&flat && q[1]==&far && q[2]==&first && q[3]==&near && q[4]==&late && !q[5]);
    BZ_Free(storage);
    // Foreground before flat glass needs partitioning even without a model pane.
    flat.next=NULL; late.next=&flat; lists[SHADER_SORT_NEAREST]=&late;
    for (int capture=0; capture<2; capture++) {
        batch_t **l[END]={0}; r_refdef.capturekind=capture;
        storage=VKBE_PaneOrder(lists,BLEND,END,l); q=l[SHADER_SORT_NEAREST];
        assert(storage && !l[BLEND] && !l[ADD] && q[0]==&flat && q[1]==&late && !q[2]);
        BZ_Free(storage); assert(!allocs && late.next==&flat);
        weapon.flags=0; late.flags=BEF_FORCENODEPTH;
    }
    r_refdef.capturekind=0; late.next=NULL; flat.next=&late; lists[SHADER_SORT_NEAREST]=&flat;
    assert(!VKBE_PaneOrder(lists,BLEND,END,v) && !allocs);
    lists[SHADER_SORT_NEAREST]=&first;
    // Overflow preserves every layer exactly once; ownership does not cross entities.
    batch_t many[257];
    for (int j=0; j<257; j++) many[j]=make(&a,&other,257-j,j?many+j-1:NULL);
    first.user.alias.surfrefs[0]=0; first.next=NULL; lists[BLEND]=many+256; lists[ADD]=NULL;
    storage=VKBE_PaneOrder(lists,BLEND,END,v); q=v[SHADER_SORT_NEAREST];
    assert(q[0]==&first && v[BLEND][0]==many && !v[BLEND][1]);
    for (int j=0; j<256; j++) assert(q[j+1]==many+256-j);
    assert(!q[257]); BZ_Free(storage); assert(!allocs);
    puts("PASS: Vulkan model panes, ties, layer ownership, capture isolation, overflow and fallback");
}
'''
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / 'order.c'
    path.write_text(program)
    exe = path.with_suffix('.exe' if os.name == 'nt' else '')
    subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=c99', '-Wall', '-Wextra',
                    '-Werror', '-I', vk, path, '-o', exe], check=True)
    subprocess.run([exe], check=True)
