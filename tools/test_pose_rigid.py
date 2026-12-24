"""Exercise both production pose dispatchers against their original scalar paths."""
from pathlib import Path
import os, shlex, subprocess, tempfile
engine=Path(__file__).resolve().parents[1]/'engine'

def function(path,fn):
    s=(engine/path).read_text(); i=s.index('static void '+fn+'(')
    return s[i:s.index('\n}',i)+2]

code=r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#define fte_restrict restrict
typedef struct { int ival; } cvar_t;
typedef float vec3_t[3], vecV_t[4];
typedef float vec_t;
typedef INDEX_T boneidx_t;
typedef struct { int numvertexes; boneidx_t (*bonenums)[4]; float (*boneweights)[4],*bones; vecV_t *xyz_array; vec3_t *normals_array,*snormals_array,*tnormals_array; } mesh_t;
cvar_t r_pose_simd;
#include "pose_rigid.h"
#ifdef FTE_POSE_SIMD
static int calls;
#define Pose_Transform(...) (calls++, Pose_Transform(__VA_ARGS__))
#endif
'''+function('common/com_mesh.c','Alias_TransformVerticies_VNST')+'\n'+function('vk/vk_backend.c','VKBE_PoseVertices')+r'''
static unsigned seed=1281;
static unsigned rnd(void){ seed^=seed<<13;seed^=seed>>17;return seed^=seed<<5; }
static float rf(void){return (int32_t)rnd()*3.72313e-9f;}
#define N 4097
#define BONES 128
static vecV_t xyz[N];
static vec3_t n[N],s[N],t[N];
static boneidx_t idx[N][4];
static float weights[N][4],matrix[12*BONES+1];
static mesh_t mesh={N,idx,weights,matrix+1,xyz,n,s,t};
struct result { vecV_t xyz[N]; vec3_t n[N],s[N],t[N]; };
static struct result r[2];
static void run(int mode,int dirs,struct result *p) {
    r_pose_simd.ival=mode;
    if (dirs<0)
        Alias_TransformVerticies_VNST(mesh.bones,mesh.numvertexes,idx[0],weights[0],xyz[0],p->xyz[0],n[0],p->n[0],s[0],p->s[0],t[0],p->t[0]);
    else
        VKBE_PoseVertices(&mesh,p->xyz,dirs&1?p->n:NULL,dirs&2?p->s:NULL,dirs&4?p->t:NULL);
}
int main(void) {
    unsigned round,i,j;int dirs;
    for(round=0;round<36;round++) {
        mesh.numvertexes=round<4?round:N;
        for(i=0;i<12*BONES;i++)mesh.bones[i]=rf();
        for(i=0;i<N;i++) {
            unsigned stop=(rnd()%4)+1;
            if(round==5)stop=1;
            for(j=0;j<4;j++) {
                idx[i][j]=j<stop?rnd()%BONES:255;
                weights[i][j]=j==stop ? (i%2?-0.f:0.f) : rf(); // nonzero junk after the terminator
                xyz[i][j]=rf();
                if(j<3){ n[i][j]=rf();s[i][j]=rf();t[i][j]=rf(); }
            }
        }
        for(dirs=-1;dirs<=7;dirs++) {
            memset(r,0x5a,sizeof r);
            run(0,dirs,&r[0]);
#ifdef FTE_POSE_SIMD
            assert(calls==0);
#endif
            run(1,dirs,&r[1]);
#ifdef FTE_POSE_SIMD
            assert(calls==(dirs<0 || (mesh.numvertexes>0 && (dirs==0 || dirs==7))));
            calls=0;
#endif
            assert(!memcmp(&r[0],&r[1],sizeof r[0]));
        }
    }
#ifdef FTE_POSE_SIMD
    puts("PASS: SSE2 vs scalar byte-identical XYZ, padding, directions, sentinel weights, 1-4 bones and partial outputs");
#else
    puts("PASS: portable scalar fallback");
#endif
#if defined(FTE_POSE_SIMD) && (defined(__GNUC__) || defined(__clang__))
    if(getenv("POSE_BENCH")) {
        for(dirs=-1;dirs<=0;dirs++) {
            int k;
            for(k=0;k<4;k++) {
                clock_t begin=clock();
                for(i=0;i<2200;i++) {
                    run(k==1||k==2,dirs,&r[0]);
                    __asm__ volatile ("" : : "m"(r[0]) : "memory");
                }
                printf("%s %s: %.2f ns/vertex\n",dirs<0?"mesh":"position",k==1||k==2?"SSE":"ref",(clock()-begin)*1e9/CLOCKS_PER_SEC/2200/N);
            }
        }
    }
#endif
}
'''
with tempfile.TemporaryDirectory() as tmp:
    for t in ['uint8_t','uint16_t','uint32_t']:
        exe=Path(tmp)/'pose'
        subprocess.run([*shlex.split(os.environ.get('CC','cc')),'-std=gnu11','-Os','-ffp-contract=off','-Wall','-Werror','-I',str(engine/'common'),'-DINDEX_T='+t,'-x','c','-','-o',exe],input=code,text=True,check=True)
        subprocess.run([exe],check=True)
