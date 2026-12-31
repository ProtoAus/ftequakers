#!/usr/bin/env python3
"""Compile the engine's predicates, matrix math and independent known rays, without Vulkan."""
from pathlib import Path
import tempfile, subprocess
engine = Path(__file__).resolve().parents[1] / 'engine'
src = (engine / 'vk/vk_backend.c').read_text()
math = (engine / 'common/mathlib.c').read_text()
struct=src[src.index('struct vk_water_history_key\n'):src.index('} vk_water_history;')+len('} vk_water_history;')]
a=src.index('static void VKBE_WaterVP(')
b=src.index('// Only VMT',a)
def extract(name):
    at=math.index(name);return math[at:math.index('\n}',at)+2]
source=r'''
#include <assert.h>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
#include <math.h>
#define max(a,b) ((a)>(b)?(a):(b))
#define min(a,b) ((a)<(b)?(a):(b))
#define DotProduct(a,b) ((a)[0]*(b)[0]+(a)[1]*(b)[1]+(a)[2]*(b)[2])
#define RP_MULTISAMPLE 1
#define Con_Printf(...) ((void)0)
enum {VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL=1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL=2, SHADER_HASREFLECT=4, SHADER_HASREFRACTDEPTH=8};
typedef int qboolean, model_t, mesh_t;
typedef float vec3_t[3];
typedef unsigned char qbyte;
#define MAX_MAP_AREA_BYTES 32
typedef struct { const char *name; } shader_t;
typedef struct {int ival; float value;} cvar_t;
static cvar_t r_capturerate, r_capturehalfrate, r_capturestagger, r_capturelog;
static double realtime,host_frametime;
static unsigned host_framecount;
struct target {unsigned framebuffer, width, height; struct {int layout;} colour,depth; unsigned rpassflags;};
struct vk_water_targets {struct target reflection,refraction;};
''' +extract('void Matrix4_Multiply(const float *a,')+'\n'+extract('qboolean Matrix4_Invert(const float *m,')+'\n'+struct+'\n'+src[a:b]+r'''
static void rays(void){
    float p[16]={.7f,0,0,0, 0,1.3f,0,0, .002f,-.001f,-1.0001f,-1, 0,0,-2,0};
    float v[16]={1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    const float eye[]={0,0,128}, delta[]={3,-2,-4};
    struct vk_water_group g={0};VKBE_WaterFrame(&g,v,eye);
    float m[16];memcpy(m,p,sizeof(m));m[2]=.12f;m[6]=-.26f;m[10]=-.45f;m[14]=-138;
    assert((g.depthvalid=VKBE_WaterDepth(m,g.inverseW)));
    // Current camera is a yaw/pitch pair away from identity. Start with VK
    // NDC, undo perspective (Y down), rotate rays to the old eye, project again.
    for(int a=-2;a<=2;a++)for(int b=-2;b<=2;b++){
        double A=a*.005,B=b*.004,c=cos(A),s=sin(A),d=cos(B),t=sin(B);
        float now[]={c,t*s,-d*s,0, 0,d,t,0, s,-t*c,d*c,0, 0,0,0,1};
        assert(VKBE_WaterTurn(&g,p,now,delta));
        for(int i=-5;i<=5;i++)for(int j=-5;j<=5;j++){
            double u=i/5.,v0=j/5.;
            double x=(u+p[8])/p[0],y=(p[9]-v0)/p[5];
            double X=c*x+t*s*y+d*s,Y=d*y-t,Z=s*x-t*c*y-d*c;
            double U=p[0]*X/(-Z)-p[8],V=-p[5]*Y/(-Z)+p[9];
            float *h=g.turn; double W=h[3]*u+h[7]*v0+h[15];
            assert(fabs(W+Z)<2e-6 && fabs((h[0]*u+h[4]*v0+h[12])/W-U)<2e-6);
            assert(fabs((h[1]*u+h[5]*v0+h[13])/W-V)<2e-6);
            assert(fabs((-Z)*350/W-350)<.001);
            // Project a known translated point through oblique old P. Compare
            // with old clip delta packed into the camera transform, as on GPU.
            double ox=X*350+delta[0],oy=Y*350+delta[1],oz=Z*350+delta[2];
            double su=m[0]*ox/-oz-m[8],sv=-m[5]*oy/-oz+m[9];
            double sz=.5+.5*(m[2]*ox+m[6]*oy+m[10]*oz+m[14])/-oz;
            double D=1/(su*h[2]+sv*h[6]+sz*h[10]+h[14]);
            assert(fabs(D+oz)<.001 && fabs((D-h[11])/W-350)<.001);
            double den=fmax(D-h[11],W*127);
            assert(fabs((U*den+h[8])/(den+h[11])-su)<2e-6);
            assert(fabs((V*den+h[9])/(den+h[11])-sv)<2e-6);
        }
    }
    p[0]=0;assert(!VKBE_WaterTurn(&g,p,v,delta));assert(!VKBE_WaterDepth(p,g.inverseW));
    p[0]=1;p[11]=0;assert(!VKBE_WaterTurn(&g,p,v,delta));assert(!VKBE_WaterDepth(p,g.inverseW));
}
int main(void){
    rays();
    const unsigned both=SHADER_HASREFLECT|SHADER_HASREFRACTDEPTH;
    const float id[16]={1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    float eye[]={0,0,128};
    struct vk_water_targets water={.reflection={1,512,288,{1},{2},0},.refraction={1,512,288,{1},{2},0}};
    model_t world=0;
    mesh_t table[3];mesh_t *members[]={table,table+1};
    struct vk_water_history_key key={.world=&world,.rw=512,.rh=288,.tw=512,.th=288,.need=both,.meshes=2,
        .plane={0,0,1,0},.projection={1,0,0,0,0,1,0,0,0,0,-1,-1,0,0,-2,0}};
#define FRAME(g,v) VKBE_WaterFrame(&vk_water_history.g,v,eye)
    r_capturerate.value=60;realtime=10;host_framecount=1;host_frametime=.002;
#define KEEP(v) VKBE_KeepWater(&key,&water,members,v,eye)
    assert(!KEEP(id));
    memcpy(&vk_water_history.key,&key,sizeof(key));
    memcpy(vk_water_history.members,members,sizeof(members));
    FRAME(refract,id);FRAME(reflect,id);
    realtime=10.008;
#define REJECT(change) do {struct vk_water_history_key k=key;struct vk_water_targets w=water; float v[16],e[3];memcpy(v,id,sizeof(v));memcpy(e,eye,sizeof(e));change;assert(!VKBE_KeepWater(&k,&w,members,v,e));assert(vk_water_history.frame==0 && !vk_water_history.refract.reused && !vk_water_history.reflect.reused);}while(0)
    REJECT(members[1]=table+2);members[1]=table+1;
    // P2571: a translated inline brush can keep its plane and all the same mesh pointers.
    REJECT(k.owner=&world);REJECT(k.ownerkey=1);REJECT(k.multiplane=true);
    REJECT(k.origin[0]=32);REJECT(k.axis[1][1]=1);REJECT(k.scale=2);
    REJECT(k.shadergen++);REJECT(k.batchgen++);REJECT(k.areabits[31]++);REJECT(k.novis++);REJECT(k.areabitsknown++);
    REJECT(k.msaa++);REJECT(k.sceneflags++);REJECT(k.colourformat++);REJECT(k.depthformat++);REJECT(k.mode++);REJECT(k.plane[3]++);
    REJECT(e[0]=.0001f);REJECT(e[2]=2000);REJECT(v[0]=.99f);REJECT(v[8]=NAN);REJECT(k.projection[0]=.01f);
    REJECT(k.server++);REJECT(k.area++);REJECT(k.cluster++);REJECT(k.cluster2++);REJECT(k.viewentity++);
    REJECT(k.samples++);REJECT(k.flags++);REJECT(k.need=0);REJECT(k.noents=1);REJECT(k.meshes=1);
    REJECT(k.fbwidth++);REJECT(k.rh++);REJECT(w.reflection.width++);REJECT(w.refraction.height++);
    REJECT(w.reflection.framebuffer=0);REJECT(w.refraction.framebuffer=0);
    REJECT(w.reflection.colour.layout=0);REJECT(w.refraction.colour.layout=0);REJECT(w.refraction.depth.layout=0);
    REJECT(host_framecount=2);host_framecount=1;
    REJECT(realtime=9);REJECT(realtime=10.013);realtime=10.008;
    REJECT(r_capturerate.value=0);r_capturerate.value=60;
    assert(KEEP(id)==both && !vk_water_history.turns);assert(!KEEP(id));
    host_framecount++;realtime=10.010;
    float turn[]={.99995f,0,-.01f,0, 0,1,0,0, .01f,0,.99995f,0, 0,0,0,1};
    assert(KEEP(turn)==both && vk_water_history.turns==both);
    host_framecount++;realtime=10.014;assert(!KEEP(turn));
    r_capturestagger.ival=1;host_frametime=.02;assert(!KEEP(turn));host_frametime=.002;
    assert(KEEP(turn)==SHADER_HASREFLECT);FRAME(refract,turn);
    host_framecount++;realtime=10.016;assert(KEEP(id)==SHADER_HASREFRACTDEPTH);
    assert(vk_water_history.turns==SHADER_HASREFRACTDEPTH);FRAME(reflect,id);
    host_framecount++;realtime=10.018;assert(KEEP(turn)==both && vk_water_history.turns==SHADER_HASREFLECT);
    host_framecount++;realtime=10.027;r_capturestagger.ival=0;assert(!KEEP(turn));
    r_capturerate.value=0;r_capturehalfrate.ival=1;
    FRAME(refract,turn);FRAME(reflect,turn);
    assert(KEEP(id)==both);host_framecount++;assert(!KEEP(id));
    r_capturehalfrate.ival=5;realtime=10.2;assert(!KEEP(id));
    key.parallax=true;memcpy(&vk_water_history.key,&key,sizeof(key));
    vk_water_history.frame=0;host_framecount=1;FRAME(refract,id);FRAME(reflect,id);
    REJECT(e[0]=4); // missing mirror inverse
    vk_water_history.reflect.depthvalid=VKBE_WaterDepth(key.projection,vk_water_history.reflect.inverseW);
    REJECT(e[0]=3;w.reflection.rpassflags=RP_MULTISAMPLE);REJECT(e[0]=3;w.reflection.depth.layout=0);
    REJECT(e[0]=11);REJECT(e[1]=NAN);REJECT(e[2]=-1);REJECT(e[2]=15);REJECT(k.parallax=false);
    eye[0]=4;assert(KEEP(id)==both && vk_water_history.turns==both);
    assert(vk_water_history.reflect.shifted && vk_water_history.refract.shifted);
    assert(vk_water_history.reflect.turn[8]==4 && vk_water_history.refract.turn[8]==4);
    FRAME(refract,id);host_framecount++;eye[0]=7;assert(KEEP(turn)==both);
    assert(vk_water_history.reflect.turn[8]==7 && vk_water_history.refract.turn[8]==3);
    host_framecount++;eye[0]=12;assert(!KEEP(id)); // one image exceeds limit
    puts("PASS: 3025 rays, translated oblique depth & UV, rotation, stagger, missing/MSAA depth, plane and displacement gates");
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe=Path(tmp)/'check'
    subprocess.run(['cc','-Wall','-Wextra','-Werror','-std=c11','-x','c','-','-lm','-o',exe],input=source,text=True,check=True)
    subprocess.run([exe],check=True)
