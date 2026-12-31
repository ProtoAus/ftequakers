#!/usr/bin/env python3
"""Actual producer/consumer, call order and P1729 predicate with small controlled inputs."""
from pathlib import Path
import subprocess,tempfile
e = Path(__file__).resolve().parents[1] / 'engine'
src=(e/'vk/vk_backend.c').read_text();gl=(e/'gl/gl_backend.c').read_text()
def extract(text,token):
    at=text.index(token);return text[at:text.index('\n}',at)+2]+'\n'
assert src.count('VKBE_WaterBeginView(host_framecount);')==1
body=extract(src,'void VKBE_DrawWorld (batch_t **worldbatches)')
assert '#ifdef GLQUAKE\n\t\tsourcewaterview = false;\n\t\tVKBE_WaterBeginView(host_framecount);' in body
assert body.index('if (!r_refdef.recurse)') < body.index('VKBE_WaterBeginView') < body.index('BE_GenModelBatches')
assert 'scene->cbuf != vk.frame->backbuf->cbuf && vk_water_history.views == 1' in src
assert 'VKBE_WaterCanShare(bs, consumer)' in src
surface=extract(src,'static qboolean BE_GenerateRefraction(batch_t *batch, shader_t *bs)\n{')
assert surface.index('!R_SourceWaterViewBatch(')<surface.index('consumer->waterlodend')<surface.index('R_SourceWaterLodCheap(batch)')<surface.index('batch = shared;')
assert 'VKBE_WaterConsumer(consumer) && VKBE_WaterFlag(consumer->passes->prog->name, "#CHEAPLOD")' in surface
lod = surface[surface.index('R_SourceWaterLodCheap(batch)'):surface.index('batch = shared;')]
assert lod.index('shaderstate.tex_refraction = r_whiteimage;') < lod.index('return true;')
select = src.split('case T_GEN_REFRACTIONDEPTH:', 1)[1].split('case T_GEN_REFLECTIONDEPTH:', 1)[0]
code=r'''
#define _GNU_SOURCE
#include <string.h>
#include <stdbool.h>
#include <assert.h>
#include <stdio.h>
#include <math.h>
#define Q_strcasestr strcasestr
#define max(a,b) ((a)>(b)?(a):(b))
typedef int qboolean;
enum {SHADER_HASREFLECT=2,T_GEN_REFRACTION=3,T_GEN_REFRACTIONDEPTH=4,T_GEN_REFLECTION=5,T_GEN_REFLECTIONDEPTH=6};
typedef struct {const char *name;int numsamplers;bool stockvkprogram;} program_t;
typedef struct {program_t *prog;int numMergedPasses,texgen;} shaderpass_t;
typedef struct shader {struct shader *remapto;program_t *prog;int numpasses,flags;shaderpass_t passes[6];float waterlodend;} shader_t;
static struct {struct {int *world;} key;unsigned viewframe,views,turns,reused;} vk_water_history;
static unsigned sourcewaterheld;
#define VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL 1
struct target { int q_colour, q_depth; struct { int layout; } depth; };
static struct { struct target refraction; } buffers, *water = &buffers;
static struct { int *tex_refraction; } shaderstate;
static int white, *r_whiteimage = &white;
static int *depth(void) {
''' + select + r'''
}
typedef float vec3_t[3];
typedef struct {vec3_t *xyz_array; int numvertexes;} mesh_t;
typedef struct {shader_t *shader; int *ent; int buildmeshes; mesh_t **mesh;unsigned firstmesh,meshes;} batch_t;
static int r_worldentity;
static vec3_t r_origin;
static struct {float value;} r_cheapwaterstart,r_cheapwaterend;
static bool R_CullBox(vec3_t lo,vec3_t hi){(void)hi;return lo[0]<-100;}
static void GLBE_MeshBox(const mesh_t *m, vec3_t lo,vec3_t hi){
    memcpy(lo,m->xyz_array[0],sizeof(vec3_t));memcpy(hi,m->xyz_array[1],sizeof(vec3_t));
}
'''+extract(src,'static void VKBE_WaterBeginView(')+extract(src,'static qboolean VKBE_WaterFlag(')+extract(src,'static qboolean VKBE_WaterConsumer(')+extract(src,'static qboolean VKBE_WaterCanShare(')+extract(gl,'static qboolean GLBE_WaterLodCheap(')+extract(gl,'qboolean R_SourceWaterLodCheap(')+r'''
int main(void){
    // A direct writer was recorded, but a later cheap RTT can submit first.
    water->refraction.depth.layout=VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    shaderstate.tex_refraction=r_whiteimage;
    assert(depth()==r_whiteimage);
    shaderstate.tex_refraction=&water->refraction.q_colour;
    assert(depth()==&water->refraction.q_depth);
    water->refraction.depth.layout=0;
    assert(depth()==r_whiteimage);
    program_t p={"vmt/water#DEPTH#PARALLAX#FLOWMAP",5,true};
    shader_t a={.remapto=&a,.numpasses=5,.flags=2,.passes={{&p,5,T_GEN_REFRACTION},{NULL,0,T_GEN_REFLECTION},{NULL,0,T_GEN_REFRACTIONDEPTH},{0},{NULL,0,T_GEN_REFLECTIONDEPTH}}};
    shader_t b=a;b.remapto=&b;
    int world=1;
    vk_water_history.key.world=&world;
    VKBE_WaterBeginView(71); // first call is an entity-only direct writer
    assert(vk_water_history.views==1 && vk_water_history.key.world==&world);
    VKBE_WaterBeginView(71); // now the offscreen world must not publish a seed
    assert(vk_water_history.views==2 && !vk_water_history.key.world);
    VKBE_WaterBeginView(72);assert(vk_water_history.views==1);
    assert(VKBE_WaterCanShare(&a,&b));
    p.name="vmt/wateranim#DEPTH#PARALLAX";assert(VKBE_WaterCanShare(&a,&b));
#define REJECT(change) do {program_t q=p;shader_t s=b;s.remapto=&s;s.passes[0].prog=&q;change; \
    vk_water_history.key.world=&world;sourcewaterheld=6;vk_water_history.turns=vk_water_history.reused=4; \
    assert(!VKBE_WaterCanShare(&a,&s));assert(!vk_water_history.key.world && sourcewaterheld==2); \
    assert(!vk_water_history.turns && !vk_water_history.reused);sourcewaterheld=6;vk_water_history.reused=6; \
    assert(!VKBE_WaterCanShare(&s,&a) && !sourcewaterheld);}while(0)
    REJECT(q.name="vmt/waterbudget#DEPTH#PARALLAX");REJECT(q.name="vmt/water#DEPTH=0#PARALLAX");
    REJECT(q.name="vmt/water#DEPTHBIAS#PARALLAX");REJECT(q.name="vmt/water#DEPTH");REJECT(q.name=NULL);
    REJECT(q.stockvkprogram=false);REJECT(q.name="vmt/water#DEPTH#PARALLAX#SCREEN");REJECT(q.name="vmt/water#SCREEN=1#DEPTH#PARALLAX");
    REJECT(q.numsamplers=4);REJECT(s.passes[0].prog=NULL);REJECT(s.passes[0].texgen=1);
    REJECT(s.passes[1].texgen=1);REJECT(s.passes[2].texgen=1);REJECT(s.passes[4].texgen=1);
    REJECT(s.prog=&q);REJECT(s.remapto=&a);REJECT(s.numpasses=6);REJECT(s.passes[0].numMergedPasses=4);
    vec3_t farv[]={{101,-5,0},{120,5,0},{102,3,0}},nearv[]={{70,0,0},{120,3,0},{90,2,0}};
    mesh_t m1={farv,3},m2={nearv,3};mesh_t *meshes[]={&m1,&m2};
    batch_t batch={&a,&r_worldentity,0,meshes,0,1};
    assert(!R_SourceWaterLodCheap(&batch));a.waterlodend=100;assert(R_SourceWaterLodCheap(&batch));
    batch.meshes=2;assert(!R_SourceWaterLodCheap(&batch));nearv[0][0]=-200;assert(R_SourceWaterLodCheap(&batch));
    a.waterlodend=-1;assert(!R_SourceWaterLodCheap(&batch));r_cheapwaterend.value=101;assert(R_SourceWaterLodCheap(&batch));
    r_origin[0]=2;assert(!R_SourceWaterLodCheap(&batch));r_origin[0]=0;batch.firstmesh=1;assert(!R_SourceWaterLodCheap(&batch));
    batch.firstmesh=0;batch.ent=NULL;assert(!R_SourceWaterLodCheap(&batch));batch.ent=&r_worldentity;batch.buildmeshes=1;assert(!R_SourceWaterLodCheap(&batch));
    puts("PASS: entity-only first writer order, 18 unsupported owner/consumer cases, stagger masks, 9 near/far/visibility gates");
}
'''
with tempfile.TemporaryDirectory() as d:
    exe=Path(d)/'test'
    subprocess.run(['cc','-std=c11','-Wall','-Wextra','-Werror','-x','c','-','-o',exe],input=code,text=True,check=True)
    subprocess.run([exe],check=True)
