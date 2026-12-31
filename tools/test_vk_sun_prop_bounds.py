#!/usr/bin/env python3
"""Source rigid sun caster rejection. Use CPATH=<Vulkan SDK>/include, CC optional."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

engine = Path(__file__).resolve().parents[1]/'engine'
code = r'''
#include "quakedef.h"
#include "vkrenderer.h"
#include "shader.h"
#include "vk_sun_prop_bounds.h"
#include <assert.h>
static float rnd(void) {
    static unsigned int x=97;
    x=x*1664525u+1013904223u;
    return (int)(x>>16)/32768.f-1;
}
static float now[16];
static void VKBE_EntityMatrices(const entity_t *e, const model_t *mod, float *m, float *mvp) { (void)e; (void)mod; (void)m; memcpy(mvp,now,sizeof(now)); }
int main(void) {
    static vecV_t verts[4]={{-1,-1,-7},{1,-1,100},{0,1,0},{-500,0,0}};
    index_t idx[]={0,1,2};
    static model_t mod;
    static entity_t ent;
    galiasinfo_t s={0};
    mesh_t mesh={0};
    vbo_t vbo={0};
    batch_t b={0};
    struct vk_sun_prop_box box;
    mod.engineflags=MDLF_SOURCEPITCH; mod.type=mod_alias; mod.meshinfo=&s;
    ent.model=&mod; b.ent=&ent; b.vbo=&vbo; b.meshes=1;
    mesh.numvertexes=s.numverts=vbo.vertcount=4;
    mesh.numindexes=s.numindexes=vbo.indexcount=3;
    mesh.xyz_array=s.ofs_skel_xyz=verts; mesh.indexes=s.ofs_indexes=idx;
    vbo.coord.vk.buff=s.vbo_skel_verts.vk.buff=(VkBuffer)(uintptr_t)0x550;
    vbo.indicies.vk.buff=s.vboindicies.vk.buff=(VkBuffer)(uintptr_t)0x771;
    float m[16]={1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,500000,1};
    #define clipped() VKBE_SunPropOutside(&b,&mesh,m,128)
    assert(!clipped()); // depth alone
    m[12]=2.001f; assert(!clipped()); // guard band
    m[12]=2.1f; assert(clipped()); // unreferenced fourth vertex irrelevant
    m[12]=-2.1f; assert(clipped());
    m[12]=0; assert(!clipped()); // same VBO at a new transform
    m[13]=4; m[7]=.0001f; assert(!clipped()); m[7]=0;
    ent.flags=RF_PORTALSLICE; assert(!clipped()); ent.flags=0;
    ent.fatness=1; assert(!clipped()); ent.fatness=0;
    mesh.vbofirstvert=1; assert(!clipped()); mesh.vbofirstvert=0;
    assert(clipped());
    VKBE_ForgetSunProp(vbo.indicies.vk.buff);
    // Reused buffer identity, new mesh contents. The model header is unchanged.
    verts[1][1]=-5; assert(!clipped());
    VKBE_ForgetSunProp(vbo.indicies.vk.buff);
    verts[1][1]=NAN; assert(!clipped()); verts[1][1]=-1;
    idx[1]=4; assert(!clipped()); idx[1]=1;
    s.nummorphs=1; assert(!clipped()); s.nummorphs=0;
    assert(clipped());
    // P2940: the same answer without the mesh, only once its box is known, and never for what it does not know.
    #define known() (memcpy(now,m,sizeof(now)), VKBE_SunPropKnownOutside(&b,128))
    b.user.alias.surfrefs[0]=0;
    assert(known());
    for (int i=0; i<2000; i++) { m[12]=rnd()*4; m[13]=rnd()*4; assert(known()==clipped()); }
    m[12]=0; m[13]=4; assert(known());
    ent.flags=RF_PORTALSLICE; assert(!known()); ent.flags=0;
    ent.fatness=1; assert(!known()); ent.fatness=0;
    s.nummorphs=1; assert(!known()); s.nummorphs=0;
    s.numverts=5; assert(!known()); s.numverts=4;
    b.user.alias.surfrefs[0]=1; assert(!known()); b.user.alias.surfrefs[0]=0;
    VKBE_ForgetSunProp(s.vboindicies.vk.buff); assert(!known()); assert(clipped() && known());
    {   // P2940: four props of one set keep their boxes; a fifth takes one place, and is found itself
        VkBuffer first=0, same[5]; int n=0;
        for (uintptr_t k=0x10000; n<5; k+=64) {
            uint64_t h=(((uint64_t)k^((uint64_t)k>>17))*UINT64_C(11400714819323198485))>>54;
            uint64_t f=(((uint64_t)(uintptr_t)first^((uint64_t)(uintptr_t)first>>17))*UINT64_C(11400714819323198485))>>54;
            if (!first) first=(VkBuffer)k;
            else if (h!=f) continue;
            same[n++]=(VkBuffer)k;
        }
        for (int i=0; i<4; i++) VKBE_SunPropFind(same[i],true)->index=same[i];
        for (int i=0; i<4; i++) { assert(VKBE_SunPropFind(same[i],false)); assert(VKBE_SunPropFind(same[i],false)->index==same[i]); }
        assert(!VKBE_SunPropFind(same[4],false));
        VKBE_SunPropFind(same[4],true)->index=same[4]; assert(VKBE_SunPropFind(same[4],false));
        n=0; for (int i=0; i<4; i++) n+=!!VKBE_SunPropFind(same[i],false);
        assert(n==3);
    }
    assert(VKBE_SunPropBox(&box,&mesh));
    int removed=0;
    for (int i=0; i<50000; i++) {
        for (int row=0; row<2; ++row) {
            m[row]=rnd(); m[4+row]=rnd(); m[8+row]=rnd()*.03f; m[12+row]=rnd()*5;
        }
        if (!VKBE_SunPropClipped(&box,m,128)) continue;
        ++removed;
        int common=15;
        for (int j=0;j<3;j++) {
            float *a=verts[idx[j]];
            float x=a[0]*m[0]+a[1]*m[4]+a[2]*m[8]+m[12];
            float y=a[0]*m[1]+a[1]*m[5]+a[2]*m[9]+m[13];
            common &= (x>1) | ((x< -1)<<1) | ((y>1)<<2) | ((y< -1)<<3);
        }
        assert(common); // all vertices beyond the SAME clip plane
    }
    assert(removed>10000 && removed<49000);
    printf("PASS: %d/50000 XY rejections, guard, shared draws, invalid geometry, handle reuse, early answer, four ways\n",removed);
    return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    test=Path(tmp)/'bounds.c'
    test.write_text(code)
    cc=shlex.split(os.environ.get('CC','cc'))
    subprocess.run([*cc,'-std=gnu11','-DVKQUAKE','-DMULTITHREAD','-Wall','-Wextra','-Werror',
                    '-DCONFIG_FILE_NAME=config_fteqw.h',*[f'-I{engine/d}' for d in ('common','client','gl','server','vk','qclib')],
                    str(test),'-lm','-o',str(test.with_suffix(''))],check=True)
    subprocess.run([test.with_suffix('')],check=True)
