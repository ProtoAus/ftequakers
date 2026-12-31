#!/usr/bin/env python3
"""Exercise the stock linked-door gate and the actual shared aperture planes."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1] / 'engine'
vk = (root / 'vk/vk_backend.c').read_text()
gl = (root / 'gl/gl_rmain.c').read_text()
mathlib = (root / 'common/mathlib.c').read_text()
renderer = (root / 'client/renderer.c').read_text()


def function(text, signature):
    start = text.index(signature)
    return text[start:text.index('\n}', start)+2] + '\n'


start = vk.index('static void R_DrawPortal(', vk.index('static qboolean VKBE_DoorAperture('))
portal = vk[start:vk.index('\n}', start)]
assert portal.index('CSQC_SetupToRenderPortal(') < portal.index('door = portalview && VKBE_DoorAperture(batch)')
assert portal.index('R_SetFrustum (') < portal.index('if (door)\n\t\tR_PortalApertureFrustum(') < portal.index('R_ObliqueNearClip(')
assert portal.index('R_ObliqueNearClip(') < portal.index('VKBE_DrawChildScene();') < portal.index('r_refdef = oldrefdef;')

fixture = r'''
#include <assert.h>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#define DotProduct(a,b) ((a)[0]*(b)[0]+(a)[1]*(b)[1]+(a)[2]*(b)[2])
#define VectorCopy(a,b) memcpy(b,a,3*sizeof(float))
#define VectorScale(a,s,b) do { for(int vi=0;vi<3;++vi) (b)[vi]=(a)[vi]*(s); } while(0)
#define min(a,b) ((a)<(b)?(a):(b))
#define max(a,b) ((a)>(b)?(a):(b))
enum { RF_WEAPONMODEL=1, RF_DEPTHHACK=2, RF_XFLIP=4, PLANE_ANYZ=5 };
typedef bool qboolean;
typedef float vec3_t[3];
typedef struct { vec3_t normal; float dist; int type,signbits; } mplane_t;
typedef struct { float m_projection_std[16],m_view[16]; struct {int width,height;} pxrect;
                 int frustum_numplanes; mplane_t frustum[6]; } refdef_t;
typedef struct { vec3_t origin,axis[3]; float scale; int flags; } entity_t;
typedef struct { vec3_t *xyz_array,*xyz2_array; int numvertexes,numbones; } mesh_t;
typedef struct { bool stockvkprogram; const char *name; } program_t;
typedef struct shader_s { struct shader_s *remapto; program_t *prog; int numpasses,numdeforms;
                          float portalfboscale; struct {program_t *prog;} passes[1]; } shader_t;
typedef struct { mesh_t **mesh; int firstmesh,meshes; entity_t *ent; shader_t *shader; } batch_t;
static struct { unsigned views,culled,off,mesh,proj,behind,whole; double area; } r_apstats;
static struct { float value; int ival; } r_portal_aperturecull={8,8}, r_novis;
static refdef_t r_refdef;
static entity_t r_worldentity;
''' + function(mathlib, 'void Matrix4_Multiply(') + function(mathlib, 'void Matrix4x4_CM_Transform4(') + \
    function(renderer, 'int SignbitsForPlane (mplane_t *out)\n{') + function(vk, 'static qboolean VKBE_DoorAperture(') + \
    function(gl, 'void R_PortalApertureFrustum(') + r'''
int main(void)
{
    program_t p={true,"ftesurf_portal"};
    shader_t s={.remapto=&s,.numpasses=1,.passes={{&p}},.portalfboscale=1};
    vec3_t lo={0}, hi={2,1,0};
    mesh_t a={.xyz_array=&lo,.numvertexes=1}, b={.xyz_array=&hi,.numvertexes=1};
    mesh_t *list[]={NULL,&a,&b};
    entity_t e={.origin={3,-2,-10},.axis={{0,1,0},{-1,0,0},{0,0,1}},.scale=2};
    batch_t batch={list,1,3,&e,&s};
    assert(VKBE_DoorAperture(&batch));
#define REJECT(before,after) do { before; assert(!VKBE_DoorAperture(&batch)); after; } while(0)
    REJECT(s.remapto=NULL,s.remapto=&s);
    REJECT(p.name="ftesurf_portalgun#OPEN",p.name="ftesurf_portal");
    REJECT(p.stockvkprogram=false,p.stockvkprogram=true);
    REJECT(s.numdeforms=1,s.numdeforms=0);
    REJECT(s.portalfboscale=.5f,s.portalfboscale=1);
    REJECT(e.flags=RF_DEPTHHACK,e.flags=0);
    REJECT(b.xyz2_array=&lo,b.xyz2_array=NULL);
    REJECT(b.numbones=32,b.numbones=0);
    REJECT(list[2]=NULL,list[2]=&b);
    assert(VKBE_DoorAperture(&batch));
    refdef_t outer={.pxrect={800,400},.m_projection_std={[0]=1,[5]=1,[10]=-1,[11]=-1,[14]=-2},
        .m_view={[0]=1,[5]=1,[10]=1,[15]=1},.frustum_numplanes=6};
    float farview[16]={[0]=1,[5]=1,[10]=1,[15]=1,[12]=-1024,[13]=300};
    r_refdef=outer;
    R_PortalApertureFrustum(&batch,&outer,farview);
    assert(r_apstats.culled==1 && r_refdef.frustum_numplanes==6);
    assert(!memcmp(&outer.frustum[4], &r_refdef.frustum[4],2*sizeof(mplane_t)));
    // Projected X range [.1,.3], Y [-.2,.2], expanded by eight pixels per side.
    for(int x=-50;x<=50;x++) for(int y=-50;y<=50;y++) {
        vec3_t pt={1024+x*.1f,-300+y*.1f,-10};
        bool in=true;
        for(int i=0;i<4;i++) {
            const mplane_t *f=&r_refdef.frustum[i];
            assert(f->type==PLANE_ANYZ && fabs(DotProduct(f->normal,f->normal)-1)<1e-5);
            if(DotProduct(f->normal,pt)<f->dist-.0002f) in=false;
        }
        assert(in==(x>=8 && x<=32 && y>=-24 && y<=24));
    }
#define WHOLE(change) do { r_refdef=outer; change; R_PortalApertureFrustum(&batch,&outer,farview); \
    assert(!memcmp(outer.frustum,r_refdef.frustum,sizeof(outer.frustum)) && r_apstats.culled==1); } while(0)
    WHOLE(r_portal_aperturecull.value=0); r_portal_aperturecull.value=8;
    WHOLE(r_refdef.m_projection_std[8]=.01f);
    WHOLE(b.xyz_array=NULL); b.xyz_array=&hi;
    WHOLE(hi[2]=6); hi[2]=0;
    WHOLE(e.scale=30; e.origin[0]=15; e.origin[1]=-25);
    assert(r_apstats.off==1 && r_apstats.proj==1 && r_apstats.mesh==1 && r_apstats.behind==1 && r_apstats.whole==1);
    puts("PASS: linked-door shader and pose gates, rolled multi-mesh aperture, 10201 far-side points, fallback and clip planes");
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'door'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-sign-compare', '-x', 'c', '-', '-lm', '-o', exe],
                   input=fixture, text=True, check=True)
    subprocess.run([exe], check=True)
