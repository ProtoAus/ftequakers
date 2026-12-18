"""Compile the CSQC session cache against a tiny bounded VM and synthetic Source model."""
from pathlib import Path
import os
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / 'engine/client/pr_csqc.c').read_text()
start = source.index('#define SNOW_TEXELS ')
cache = source[start:source.index('\n}', start) + 2]
header = r'''
#include <assert.h>
#include <string.h>
#include <stdio.h>
#define QCBUILTIN
#define countof(x) (sizeof(x)/sizeof(*(x)))
#define MLS_LOADED 1
#define MDLF_SOURCEBSP 1
#define OFS_PARM0 0
#define OFS_PARM1 1
#define OFS_PARM2 2
#define OFS_PARM3 3
#define OFS_PARM4 4
#define OFS_PARM5 5
#define OFS_RETURN 6
#define G_FLOAT(n) params[n]
#define G_INT(n) offsets[n]
#define G_VECTOR(n) v[n]
#define VectorCopy(a,b) memcpy(b,a,sizeof(vec3_t))
#define VectorCompare(a,b) (!memcmp(a,b,sizeof(vec3_t)))
#define Q_strncpyz(dst,src,n) snprintf(dst,n,"%s",src)
#define PR_GetStringOfs(vm,n) key
struct globalvars_s {int unused;};
typedef struct {int callargc; char *stringtable; int stringtablesize;} pubprogfuncs_t;
static void *PR_GetWriteQCPtr(pubprogfuncs_t *p, int off, int n) {
    // Allocation reserve can exceed the actually committed extent here.
    assert(off > 0 && off <= p->stringtablesize - n);
    return p->stringtable + off;
}
typedef float vec3_t[3];
typedef struct {unsigned loadstate,engineflags,checksum;} model_t;
static struct {model_t *worldmodel;} csqc_world;
static float params[7]; static vec3_t v[3]; static int offsets[7];
static char key[65]; static int csprogs_checksum=1;
'''
control = r'''
static unsigned data[SNOW_TEXELS*2+2];
static pubprogfuncs_t vm={6,(char*)data,sizeof(data)};
static int call(int write) { params[0]=write; PF_cl_snowtilecache(&vm,NULL); return params[6]; }
int main(void) {
    model_t map={1,1,10}; csqc_world.worldmodel=&map;
    offsets[4]=4; offsets[5]=4+4*SNOW_TEXELS;
    memset(key,'a',64); data[0]=data[2*SNOW_TEXELS+1]=0x42;
    data[1]=0xff1122aa; data[SNOW_TEXELS+1]=0xffababcd;
    assert(!call(0)); assert(call(1)); data[1]=data[SNOW_TEXELS+1]=0;
    assert(call(0)); assert(data[1]==0xff112200 && data[SNOW_TEXELS+1]==0xffababcd);
    map.checksum++; assert(!call(0)); map.checksum--;
    csprogs_checksum++; assert(!call(0)); csprogs_checksum--;
    key[0]='b'; assert(!call(0)); key[0]='a';
    v[1][1]=1024; assert(!call(0)); v[1][1]=0;
    v[2][2]=12; assert(!call(0)); v[2][2]=0;
    offsets[4]=-1; assert(!call(0)); offsets[4]=5; assert(!call(0)); offsets[4]=4;
    offsets[5]+=5; assert(!call(1) && !call(0)); offsets[5]-=5;
    assert(call(0)); assert(data[0]==0x42 && data[2*SNOW_TEXELS+1]==0x42);
    for (int i=1;i<=16;i++) { v[1][0]=i; assert(call(1)); }
    v[1][0]=0; assert(!call(0)); v[1][0]=1; assert(call(0));
    puts("PASS: static cache key, pressure isolation, bounds and eviction");
}
'''
def test_vk_dispatch():
    vk = (Path(__file__).resolve().parents[1] / 'engine/vk/vk_backend.c').read_text()
    dispatch = vk.split('memset(cbe->snow_settings,', 1)[1].split('VKBE_SnowUniforms(cbe);', 1)[0]
    for name in ['models/snow/flakes.iqm', 'models/christmas/flakes.iqm', 'models/christmas/flakes16.iqm']:
        assert f'!strcmp(mod->name, "{name}")' in dispatch, name
    print('PASS: Vulkan snow uniforms select full and quarter meshes')


if __name__ == '__main__':
    test_vk_dispatch()
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / 'cache.c'
        p.write_text(header + cache + control)
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Werror', str(p), '-o', str(p.with_suffix(''))], check=True)
        subprocess.run([str(p.with_suffix(''))], check=True)
