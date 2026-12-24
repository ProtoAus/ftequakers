#!/usr/bin/env python3
"""Movie lighting: exercise the real probe solver and check all three GL readers."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

engine = Path(__file__).resolve().parents[1] / 'engine'
source = (engine / 'gl/gl_raytrace.h').read_text()
shader = (engine / 'shaders/glsl/ftesurf_raytrace.glsl').read_text()
header = int(re.search(r'^#define RAY_HEADER (\d+)', source, re.M)[1])
first = int(re.search(r'^#define RAY_FIRST (\d+)', source, re.M)[1])
assert header == 31 + 5*32 + 6 and first == header+1 and f'node = {first};' in shader
assert 'rays.camera[30][3] = end + RAY_GEOMETRY*n;' in source and 'int(readTree(30).w)' in shader
assert '!!samps =COMPOSITEGI transport=5' in shader
assert 'int i = 31+5*k;' in shader

# Each synthetic probe contributes four lights encoding the vertex itself.
# Exact reconstruction tests the weights, including on negative grid cells,
# coincident fractions and either side of a tetrahedron or grid boundary.
fixture = r'''
#include <assert.h>
#include <math.h>
#include <string.h>
#define min(a,b) ((a)<(b)?(a):(b))
#define bound(a,b,c) ((b)<(a)?(a):min(b,c))
#define SRCLIGHT_MAX 4
#define SRCLIGHT_VEC4S 22
typedef float vec3_t[3], vec4_t[4];
static struct { vec4_t camera[RAY_HEADER]; } rays;
struct model { int (*LightPointSource)(struct model *, const vec3_t, int, float *); };
static struct { struct model *worldmodel; } cl;
static const int true = 1;
static int light_type = 1;
static int sample(struct model *m, const vec3_t vertex, int nosun, float *data)
{
    assert(nosun == 1);
    memset(data,0,sizeof(vec4_t)*SRCLIGHT_VEC4S);
    data[3] = 5;
    for (int k=0; k<4; k++) {
        int offset = 24+k*16;
        data[offset] = k;
        data[offset+3] = light_type;
        for (int j=0; j<3; j++) data[offset+4+j] = vertex[j];
    }
    return 1;
}
'''
checks = r'''
static void check(vec3_t p)
{
    int count = Ray_VolumeLights(p,0);
    assert(count >= 4 && count <= 16);
    for (int repeat=1; repeat<=2; repeat++) {
        vec3_t reconstructed = {0};
        float sum = 0;
        for (int i=0; i<count; i+=4) {
            float weight = rays.camera[35+5*i][0];
            assert(weight > 0 && weight <= repeat);
            sum += weight;
            for (int j=0; j<3; j++)
                reconstructed[j] += weight * rays.camera[32+5*i][j];
        }
        assert(fabs(sum-repeat) < 1e-5);
        for (int j=0; j<3; j++) assert(fabs(reconstructed[j]/repeat-p[j]) < 0.002);
        if (repeat == 1) assert(Ray_VolumeLights(p,count)==count);
    }
}
int main(void)
{
    struct model world = {sample};
    cl.worldmodel = &world;
    light_type = 0;
    assert(Ray_VolumeLights((vec3_t){0,0,0},0)==0);
    light_type = 1;
    check((vec3_t){0,0,0});
    check((vec3_t){-192,0,192});
    check((vec3_t){-96,96,96});
    for (int i=-500; i<=500; i++) {
        check((vec3_t){i*0.68f, -80.3f, 120.2f});
        check((vec3_t){-192.0f+i*0.0001f, 36.0f, 36.0f-i*0.002f});
    }
    int n = Ray_VolumeLights((vec3_t){-10,15,57},0);
    assert(n==16);
    n = Ray_VolumeLights((vec3_t){420,644,939},n);
    assert(n==32);
    assert(Ray_VolumeLights((vec3_t){5000,0,0},n)==32);
    return 0;
}
'''
solver = source[source.index('static int Ray_VolumeLights('):source.index('static void Ray_Camera(')]
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp)/'probe'
    subprocess.run([os.environ.get('CC','cc'), '-std=c99', '-Wall', '-Werror', '-O1',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    f'-DRAY_HEADER={header}', '-x', 'c', '-', '-lm', '-o', exe],
                   input=fixture+solver+checks, text=True, check=True)
    subprocess.run([exe], check=True)
print('Volume probes: interpolation, boundaries, deduplication and capacity passed')

# Standalone fragment syntax only. Runtime tests must exercise FTE's own
# permutation and sampler plumbing, FBO formats and actual BSP visibility.
validator = shutil.which('glslangValidator')
if validator:
    body = shader.split('#include "sys/defs.h"', 1)[1]
    for version in ('130', '450 compatibility'):
        for mode in ('BASE', 'TRACEGI', 'COMPOSITEGI'):
            stages = f'#version {version}\n#define FRAGMENT_SHADER\n#define {mode}\n'
            uniforms = 'uniform sampler2D s_scene,s_depth,s_tree,s_albedo,s_baked;\n'
            if mode == 'COMPOSITEGI':
                uniforms += 'uniform sampler2D s_transport;\n'
            subprocess.run([validator, '--stdin', '-S', 'frag'], input=stages+uniforms+body,
                           text=True, check=True)
    print('Movie lighting: base, transport and composite GLSL fragments passed')
else:
    print('SKIP fragment syntax: glslangValidator not installed')
