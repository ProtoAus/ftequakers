#!/usr/bin/env python3
"""Exercise Vulkan's actual scene wrappers and nested Refract selector without a display."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

e = Path(__file__).resolve().parents[1] / 'engine'
init = (e / 'vk/vk_init.c').read_text()
be = (e / 'vk/vk_backend.c').read_text()


def function(text, name):
    start = text.index(name)
    return text[start:text.index('\n}', start)+2]+'\n'


assert init.count('Surf_DrawWorld();') == 1
assert init.count('VK_R_DrawScene(') == 4  # definition, flat scene, VR eye, cubemap face
assert be.index('VKBE_DrawChildScene();') < be.index('r_refdef = oldrefdef;', be.index('VKBE_DrawChildScene();'))
sky = be[be.index('if (sky->meshes > sky->firstmesh && R_DrawSkyroom'):]
assert sky.index('cl_numvisedicts = count;') < sky.index('BE_ClearView(false)')
assert 'return r_refdef.recurse ? VKBE_NestedRefractTexture() : *VKBE_CurrentRenderSlot();' in be
assert 'slot = VKBE_CurrentRenderSlot();' in function(be, 'static qboolean T_Gen_CurrentRender(qboolean screendepth)')
assert 'if (pass->texgen != T_GEN_CURRENTRENDER || r_refdef.recurse)' in be

code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <limits.h>
#include <stdio.h>
typedef bool qboolean;
typedef int model_t;
typedef struct {int ival;} cvar_t;
enum {R_MAX_RECURSE=6, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL=5};
enum {PTI_2D_ARRAY=2, VK_NULL_HANDLE=0};
static struct {int view,sampler,layout,type,layers,image;} img={1,1,5,PTI_2D_ARRAY,1,1};
typedef struct {int ready; typeof(img) *vkimage;} *texid_t;
#define TEXLOADED(t) ((t) && (t)->ready)
#define min(x,y) ((x)<(y)?(x):(y))
static struct {texid_t tex_currentrender,tex_directrender;} shaderstate;
static struct {int splitclients, playerview[2], servercount; model_t *worldmodel;} cl;
static struct {int vr;} vid;
enum {STEREO_OFF=0};
static struct target {int cbuf, cubeface;} screen={7,0},scene={8,0};
static struct clientframe {struct target *backbuf;} current={&screen};
static struct {struct clientframe *frame; struct target *rendertarg;} vk={&current,&scene};
static struct {int recurse, capturekind, visskipfrom, visskipto, stereomethod,*playerview;
    struct {char texname[8];} rt_destcolour[1],rt_depth;} r_refdef;
static qboolean vk_scene_census;
cvar_t r_nestedents;
static int cl_numvisedicts, r_visdynamic, r_secondaryview;
static unsigned r_vs_frames,r_vs_views[6],r_vs_capviews,r_vs_caphist[4];
static int world,other,level,walks,queued,slots[128];
static const model_t *vk_refract_world;
static unsigned vk_refract_frame,vk_refract_server,vk_refract_epoch;
static int vk_refract_writer;
static texid_t r_blackimage;
static void Surf_DrawWorld(void);
static void RQ_RenderBatchClear(void){assert(!level && cl_numvisedicts==7); queued++;}
static void R_ViewStatsEnter(int d,double *t,int *n){assert(level++==d);*t=1;*n=d;}
static int R_ViewStatsKind(void){return r_refdef.capturekind ? 1:3;}
static void R_ViewStatsLeave(int d,double t,int n,int kind){assert(--level==d && n==d && t==1 && (!d ? !kind : kind));}
''' + function(init, 'static void VK_R_DrawScene(') + function(be, 'static void VKBE_DrawChildScene(') + function(
    be, 'static texid_t *VKBE_CurrentRenderSlot(') + function(be, 'static qboolean VKBE_RefractPrimaryView(') + function(
    be, 'static texid_t VKBE_NestedRefractTexture(') + function(
    be, 'static qboolean VKBE_ArrayTextureReady(') + function(be, 'static qboolean VKBE_RefractArrayReady(') + r'''
static void Surf_DrawWorld(void) {
    const int depth=r_refdef.recurse;
    int n=cl_numvisedicts;
    assert(r_visdynamic==4 && n==4+3*depth);
    assert(r_refdef.visskipfrom==(depth && r_nestedents.ival ? 4:0));
    assert(r_refdef.visskipto==(depth && r_nestedents.ival ? n:0));
    for(int i=0;i<3;i++) slots[cl_numvisedicts++]=depth;
    walks++;
    if(depth<2) for(int i=0;i<2;i++) {
        typeof(r_refdef) parent=r_refdef;
        r_refdef.recurse++; r_refdef.capturekind=i;
        VKBE_DrawChildScene(); r_refdef=parent;
        assert(cl_numvisedicts==n+3);
        for(int j=n;j<n+3;j++) assert(slots[j]==depth);
    }
}
int main(void) {
    r_visdynamic=31;cl_numvisedicts=4;r_refdef.visskipfrom=23;r_refdef.visskipto=29;
    for(int i=0;i<4;i++) {
        vk_scene_census=!(i&1); r_nestedents.ival=!!(i&2);
        VK_R_DrawScene(i&1);
        assert(vk_scene_census==!(i&1));
        assert(level==0 && r_visdynamic==31 && cl_numvisedicts==4);
        assert(r_refdef.visskipfrom==23 && r_refdef.visskipto==29);
    }
    assert(queued==4 && walks==28 && r_vs_frames==2 && r_vs_caphist[3]==2);
    assert(r_vs_views[0]==2 && r_vs_views[1]==4 && r_vs_views[2]==8);
    typeof(*r_blackimage) black={0},ready={1,&img};
    r_blackimage=&black;shaderstate.tex_currentrender=&ready;
    r_refdef.playerview=cl.playerview;cl.splitclients=1;
    vk_refract_frame=UINT_MAX;vk_refract_epoch=0; // unsigned wrap, one frame old
    cl.worldmodel=&world;assert(VKBE_NestedRefractTexture()==r_blackimage);
    vk_refract_world=&world;assert(VKBE_NestedRefractTexture()==&ready);
#define REJECT(field,bad) do {typeof(field) old=field;field=bad;assert(VKBE_NestedRefractTexture()==r_blackimage);field=old;}while(0)
    REJECT(cl.worldmodel,&other);REJECT(cl.servercount,1);REJECT(cl.splitclients,2);
    REJECT(r_refdef.playerview,cl.playerview+1);REJECT(r_secondaryview,1);REJECT(vid.vr,1);
    REJECT(r_refdef.rt_destcolour[0].texname[0],1);REJECT(r_refdef.rt_depth.texname[0],1);
    REJECT(vk_refract_epoch,1);REJECT(ready.ready,0);REJECT(ready.vkimage,NULL);
    REJECT(vk.rendertarg,&screen);REJECT(vk.frame,NULL);REJECT(r_refdef.stereomethod,1);
    REJECT(scene.cubeface,1);REJECT(scene.cbuf,0);REJECT(screen.cbuf,scene.cbuf);
    // Separate RTTs submit before the main command buffer. No cross-buffer borrowing.
    vk_refract_frame=vk_refract_epoch;vk_refract_writer=scene.cbuf;
    assert(VKBE_NestedRefractTexture()==&ready);
    REJECT(vk_refract_writer,screen.cbuf);REJECT(vk_refract_writer,9);
    REJECT(img.sampler,0);REJECT(img.view,0);REJECT(img.layout,1);
    assert(VKBE_NestedRefractTexture()==&ready);
    // Record the direct view first, publish an equally sized RTT, then simulate
    // reversed execution and the next frame. Direct stores must not touch the RTT.
    vk.rendertarg=&screen;texid_t *late=VKBE_CurrentRenderSlot();
    assert(!VKBE_RefractPrimaryView());
    vk.rendertarg=&scene;texid_t *early=VKBE_CurrentRenderSlot();
    assert(late!=early && VKBE_RefractPrimaryView());
    *early=&ready; *late=&black; vk_refract_epoch++; vk_refract_writer=0;
    assert(VKBE_NestedRefractTexture()==&ready && *late==&black);
    assert(VKBE_RefractArrayReady(&ready));
    img.type=0; assert(!VKBE_RefractArrayReady(&ready)); img.type=PTI_2D_ARRAY;
    img.layout=0; assert(!VKBE_RefractArrayReady(&ready)); img.layout=5;
    ready.ready=0; assert(!VKBE_RefractArrayReady(&ready));
    puts("PASS: sibling and recursive isolation, opt-out, census, reversed submission, array and fallback guards");
}
'''
if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'nested'
        subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', '-Wall', '-Werror',
                        '-x', 'c', '-', '-o', exe], input=code, text=True, check=True)
        subprocess.run([exe], check=True)
