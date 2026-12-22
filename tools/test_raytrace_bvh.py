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
assert f'node = {header};' in shader and header >= 12+4*4
assert f'min(node,first+{4*stride}); i += {stride}' in shader
assert stride == 7 and 'readTree(surface+6)' in shader
assert shader.count('vec4 readTree(') == 1
geometry = src[src.index('#define RAY_WIDTH'):src.index('} raytri_t;') + len('} raytri_t;')]
builder = src[src.index('static int Ray_Node('):src.index('static qboolean Ray_Surface(')]
fixture = r'''
#include <assert.h>
#include <stdlib.h>
#include <string.h>
typedef float vec3_t[3], vec4_t[4];
#define min(a,b) ((a)<(b)?(a):(b))
#define max(a,b) ((a)>(b)?(a):(b))
#define VectorCopy(a,b) memcpy(b,a,sizeof(vec3_t))
'''
checks = r'''
// Traverse as the shader does, validating every skip link, parent box and
// packed edge, including the first leaf across a texture row boundary.
static int walk(vec4_t *tree, int node, int limit, int parent, int *seen, int n)
{
    assert(node >= RAY_HEADER && node+2 <= limit);
    int end = tree[node][3], count = tree[node+1][3];
    assert(end <= limit && end > node+2 && count >= 0 && count <= 4);
    if (parent)
        for (int k=0; k<3; k++) {
            assert(tree[parent][k] <= tree[node][k]);
            assert(tree[parent+1][k] >= tree[node+1][k]);
        }
    if (!count) {
        int right = walk(tree,node+2,end,node,seen,n);
        assert(walk(tree,right,end,node,seen,n) == end);
    } else {
        assert(end == node+2+RAY_STRIDE*count);
        for (int i=node+2; i<end; i+=RAY_STRIDE) {
            int id = tree[i][3];
            assert(id>=0 && id<n && !seen[id]++);
            for (int j=0; j<3; j++)
                for (int k=0; k<3; k++) {
                    float v = tree[i][k]+(j ? tree[i+j][k] : 0);
                    assert(tree[node][k] < v && tree[node+1][k] > v);
                }
        }
    }
    return end;
}
int main(void)
{
    const int sizes[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 16, 31, 128, 285, 1000, 4096, 66068};
    for (int mode=0; mode<3; mode++)
        for (size_t s=0; s<sizeof(sizes)/sizeof(*sizes); s++) {
            int n = sizes[s];
            raytri_t *t = calloc(n,sizeof(*t));
            int *seen = calloc(n,sizeof(*seen));
            int limit = RAY_HEADER + (4+RAY_STRIDE)*n;
            vec4_t *tree = calloc(limit,sizeof(*tree));
            assert(t && tree && seen);
            for (int i=0; i<n; i++) {
                t[i].data[0][3]=i;
                t[i].data[1][0]=-4;
                t[i].data[2][1]=3;
                for (int k=0; k<3; k++) {
                    float p = mode==0 ? 0 : mode==1 ? (i==0 ? 16384 : -8192) : rand()%32768-16384;
                    t[i].data[0][k]=p;
                    t[i].centre[k]=p+(t[i].data[1][k]+t[i].data[2][k])/3;
                }
            }
            int end=Ray_Node(tree,RAY_HEADER,t,n);
            assert(end<=limit && walk(tree,RAY_HEADER,end,0,seen,n)==end);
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
                   input=fixture + geometry + builder + checks, text=True, check=True)
    subprocess.run([exe], check=True)
print('Ray reflection BVH: threaded traversal, bounds, coverage and skewed splits passed')
