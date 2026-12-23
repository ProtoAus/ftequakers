#!/usr/bin/env python3
"""Exercise the movie renderer's real BVH builder, independent of a window or map."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

engine = Path(__file__).resolve().parents[1] / 'engine'
src = (engine / 'gl/gl_raytrace.h').read_text()
shader = (engine / 'shaders/glsl/ftesurf_raytrace.glsl').read_text()
# The GL 1.30 reader addresses a flat array using the C writer's layout.
# Changing a header or vertex stride in just one of them scrambles every ray.
def define(name):
    return int(re.search(r'^#define ' + name + r' (\d+)', src, re.M)[1])


width, header, stride = map(define, ('RAY_WIDTH', 'RAY_HEADER', 'RAY_STRIDE'))
assert width == 1 << (width.bit_length() - 1)
assert f'ivec2(i & {width-1}, i >> {width.bit_length()-1})' in shader
first, hot = map(define, ('RAY_FIRST', 'RAY_GEOMETRY'))
assert f'node = {first};' in shader and first >= header >= 12+4*4 and first%2 == 0
assert f'int at = end + {hot}*i;' in shader and f'{stride-hot}*hit + field-{hot}' in shader
assert stride == 8 and 'readHit(surface,6)' in shader and 'readHit(hit,7)' in shader
assert 'readTree(surface' not in shader and 'readTree(hit' not in shader
assert shader.count('vec4 readTree(') == 1
geometry = src[src.index('#define RAY_WIDTH'):src.index('} raytri_t;') + len('} raytri_t;')]
builder = src[src.index('#define RAY_BINS'):src.index('static qboolean Ray_Surface(')]
fixture = r'''
#include <assert.h>
#include <stdlib.h>
#include <string.h>
typedef float vec3_t[3], vec4_t[4];
#define min(a,b) ((a)<(b)?(a):(b))
#define max(a,b) ((a)>(b)?(a):(b))
#define VectorCopy(a,b) memcpy(b,a,sizeof(vec3_t))
'''
header_upload = src[src.index('static void Ray_UploadCamera('):src.index('static void Ray_BindMaterials(')]
assert 'rays.uploaded = false;' in src[src.index('static qboolean Ray_Build('):src.index('static void Ray_Release(')]
upload_fixture = r'''
#include <stdbool.h>
#define GL_MTBind(unit,target,texture) ((void)0)
#define qglTexSubImage2D(...) (++writes)
static int writes;
static struct {
    vec4_t camera[RAY_HEADER], lastcamera[RAY_HEADER];
    bool uploaded;
} rays;
'''
checks = r'''
// Traverse as the shader does, validating every skip link, parent box and
// packed edge, including the first leaf across a texture row boundary.
static int walk(vec4_t *tree, int node, int limit, int parent, int *seen, int n)
{
    assert(node >= RAY_FIRST && node+2 <= limit && !(node&1));
    int end = tree[node][3], key = tree[node+1][3];
    assert(end <= limit && end >= node+2 && key >= 0);
    if (parent)
        for (int k=0; k<3; k++) {
            assert(tree[parent][k] <= tree[node][k]);
            assert(tree[parent+1][k] >= tree[node+1][k]);
        }
    if (!key) {
        int right = walk(tree,node+2,end,node,seen,n);
        assert(walk(tree,right,end,node,seen,n) == end);
    } else {
        int hot=tree[RAY_FIRST][3], cold=hot+RAY_GEOMETRY*n;
        int first=(key-1)>>2, count=((key-1)&3)+1;
        assert(end==node+2 && first+count<=n);
        for (int t=first; t<first+count; t++) {
            int i=hot+t*RAY_GEOMETRY;
            int id=tree[i][3];
            assert(id>=0 && id<n && !seen[id]++);
            for (int k=0;k<RAY_STRIDE-RAY_GEOMETRY;k++)
                assert(tree[cold+t*(RAY_STRIDE-RAY_GEOMETRY)+k][0]==id*8+k);
            for (int j=0; j<3; j++)
                for (int k=0; k<3; k++) {
                    float v = tree[i][k]+(j ? tree[i+j][k] : 0);
                    assert(tree[node][k] < v && tree[node+1][k] > v);
                }
        }
    }
    return end;
}
// Interleaved strips: their long axis is X but every centre has the same
// X. A mesh-order split makes vertical rays visit many overlapping leaves.
// Check actual candidate counts, not CPU timings, and require every target.
static void strips(void)
{
    enum { N = 256 };
    raytri_t t[N] = {0};
    vec4_t tree[RAY_FIRST+(4+RAY_STRIDE)*N];
    for (int i=0; i<N; i++) {
        int row = (i*73)%N;
        t[i].data[0][1] = row*4;
        t[i].data[0][3] = row;
        t[i].data[1][0] = 4096;
        t[i].data[2][1] = 3;
        t[i].centre[0] = 4096.0f/3;
        t[i].centre[1] = row*4+1;
    }
    int end = Ray_Pack(tree,t,N);
    for (int row=0; row<N; row++) {
        float y = row*4+1;
        int candidates = 0, found = 0;
        for (int i=RAY_FIRST; i<end; ) {
            int next = tree[i][3];
            if (y>=tree[i][1] && y<=tree[i+1][1]) {
                if (tree[i+1][3]==0) { i+=2; continue; }
                int key=(int)tree[i+1][3]-1;
                for (int j=0; j<=(key&3); j++) {
                    candidates++;
                    found += tree[end+RAY_GEOMETRY*((key>>2)+j)][3]==row;
                }
            }
            i = next;
        }
        assert(found==1 && candidates<=4);
    }
}
// Rays use one texture for both geometry and the current view. A second
// draw can reuse its header, except when the HDR value or view has changed.
static void uploads(void)
{
    Ray_UploadCamera();
    assert(writes==1);
    Ray_UploadCamera();
    assert(writes==1);
    rays.camera[4][3] = 2;
    Ray_UploadCamera();
    assert(writes==2);
    rays.camera[0][1] = 72;
    Ray_UploadCamera();
    Ray_UploadCamera();
    assert(writes==3);
    rays.uploaded = 0;
    Ray_UploadCamera();
    assert(writes==4);
}
int main(void)
{
    uploads();
    strips();
    const int sizes[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 16, 31, 128, 285, 1000, 4096, 66068};
    for (int mode=0; mode<3; mode++)
        for (size_t s=0; s<sizeof(sizes)/sizeof(*sizes); s++) {
            int n = sizes[s];
            raytri_t *t = calloc(n,sizeof(*t));
            int *seen = calloc(n,sizeof(*seen));
            int limit = RAY_FIRST + (4+RAY_STRIDE)*n;
            vec4_t *tree = calloc(limit,sizeof(*tree));
            assert(t && tree && seen);
            for (int i=0; i<n; i++) {
                t[i].data[0][3]=i;
                for (int k=0;k<RAY_STRIDE-RAY_GEOMETRY;k++)
                    t[i].data[RAY_GEOMETRY+k][0]=i*8+k;
                t[i].data[1][0]=-4;
                t[i].data[2][1]=3;
                for (int k=0; k<3; k++) {
                    float p = mode==0 ? 0 : mode==1 ? (i==0 ? 16384 : -8192) : rand()%32768-16384;
                    t[i].data[0][k]=p;
                    t[i].centre[k]=p+(t[i].data[1][k]+t[i].data[2][k])/3;
                }
            }
            int end=Ray_Pack(tree,t,n);
            assert(end+RAY_STRIDE*n<=limit && walk(tree,RAY_FIRST,end,0,seen,n)==end);
            for (int i=0; i<n; i++) assert(seen[i]==1);
            free(tree); free(seen); free(t);
        }
    return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'check'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c99', '-Wall', '-Werror', '-O1',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-x', 'c', '-', '-o', exe],
                   input='\n'.join((fixture, geometry, builder, upload_fixture, header_upload, checks)),
                   text=True, check=True)
    subprocess.run([exe], check=True)
print('Ray reflection BVH: traversal, bounds, coverage, skewed splits, strip pruning and header uploads passed')
