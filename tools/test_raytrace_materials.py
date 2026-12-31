#!/usr/bin/env python3
"""Exercise the GL material ray library with synthetic triangles and no game assets.

Linux: python3 tools/test_raytrace_materials.py (cc, EGL, GL, glslangValidator).
Run the engine too: the real VMT permutations and water captures need a map.
"""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
shader = (root / 'engine/shaders/glsl/ftesurf_raytrace.glsl').read_text()
# Same slice and defines as Ray_BindMaterials + Shader_BeginPermutation.
library = shader[shader.index('#ifdef FTE_MATERIAL_RAYS'):]
water = (root / 'plugins/hl2/glsl/vmt/water.glsl').read_text().split('#include "sys/defs.h"', 1)[1]
water = water.replace('#include "sys/fog.h"', '')
begin = water.rindex('#ifdef DEPTH', 0, water.index('float eyeDepth('))
depth = water[begin:water.index('void main (void)', begin)]
fragment = '''#version 130
#define FTE_MATERIAL_RAYS
#define FRAGMENT_SHADER
''' + library + '''
uniform sampler2D s_refractdepth;
const mat4 m_projection = mat4(1,0,0,0, 0,1,0,0, 0,0,-1,-1, 0,0,-2,0);
#define DEPTH
''' + depth + '''
void main()
{
    vec3 origin = vec3(0.0), ray = vec3(0,0,1), probe = vec3(0,0,1);
    int pixel = int(gl_FragCoord.x);
    float scale = 0.25;
    if (readTree(5).z > 2048.0) // overlapped boxes, no hit within the walk budget
    {
        int end = int(readTree(5).z);
        vec3 n; vec2 b; float d = 10.0;
        int hit = traceRay(origin,ray,d,end,n,b);
        gl_FragColor = vec4(hit==-2,unblocked(origin,ray,10.0,end),hit==-1,1.0);
        return;
    }
    if (pixel == 0) // hit replaces even a bright blue fallback
        gl_FragColor = vec4(materialReflection(origin,ray,probe),1);
    if (pixel == 1) // an unbuilt probe's scale must not dim a hit
    {
        vec3 env = materialEnvironment(origin,ray,probe,scale);
        gl_FragColor = vec4(env*scale,1);
    }
    if (pixel == 2) // a miss preserves that same probe and scale
    {
        vec3 env = materialEnvironment(origin,vec3(1,0,0),probe,scale);
        gl_FragColor = vec4(env*scale,1);
    }
    if (pixel == 3) // transmission keeps its own strength and distance
    {
        vec4 t = traceTransmission(origin,-ray,true);
        gl_FragColor = vec4(t.rgb,t.a/4.0);
    }
    if (pixel == 4)
        gl_FragColor = traceTransmission(origin,vec3(1,0,0),true);
    if (pixel == 5) // invalid normals cannot produce a hit
        gl_FragColor = vec4(materialReflection(origin,vec3(0),probe),1);
    if (pixel == 7) // source alpha bytes are (255,0,255), so 75% of the second base
        gl_FragColor = vec4(hitAlbedo(4,vec2(0.25),vec2(0.0),2.0),1.0);
    if (pixel == 8) // a nearer sibling beats a far hit; first coplanar triangle wins
    {
        vec3 n; vec2 b; float d = 8.0;
        int hit = traceRay(origin,ray,d,204,n,b);
        gl_FragColor = vec4(float(hit==1),d/4.0,b);
    }
    if (pixel == 9) // strict finite endpoints and any-hit visibility
        gl_FragColor = vec4(unblocked(origin,ray,2.0,204),unblocked(origin,ray,2.01,204),
                            unblocked(origin,-ray,1.99,204),unblocked(origin,-ray,3.0,204));
    if (pixel == 10) // first blocker is sky, not the closest triangle
    {
        vec3 n; vec2 b; float d = 8.0;
        int hit = walkRay(origin,ray,d,204,n,b,true);
        vec3 above = vec3(0,0,3);
        gl_FragColor = vec4(hit==0,readHit(hit,0).w==-2.0,
                            unblocked(above,ray,1.0,204),unblocked(above,ray,1.01,204));
    }
    if (pixel == 6) // nearest depth differs by >1 unit on a slope; the subpixel hit is exact
    {
        vec2 uv = vec2(0.25,0.5);
        gl_FragColor = vec4(hitConfidence(uv,100.0), hitConfidence(uv,106.0),
                            hitConfidence(uv+vec2(0.5,0),100.0), 1.0);
    }
}
'''

# Four 8x8 tiles, red reflection and green transmission at every pixel.
# Change individual rejection inputs without disturbing the paired ray.
temporal_fragment = '''#version 430 compatibility
#define FTE_MATERIAL_RAYS
#define FTE_TEMPORAL_RAYS
#define FTE_WATER_RAYS
#define FRAGMENT_SHADER
''' + library + '''
uniform int change;
void main()
{
    vec3 p = vec3(gl_FragCoord.xy/16.0-0.5,change==1 ? 0.5 : 0.0);
    // Move one pixel diagonally. Give neighbouring world points different
    // directions so sampling the current pixel or flipping Y fails the test.
    if (change==5) p.xy += vec2(1.0/16.0);
    vec3 dir = normalize(vec3(change==2 ? 0.1 : 0.0,0,1));
    if (change>=4) dir = normalize(vec3(mod(floor(p.xy*16.0+8.0),2.0)*0.03,1));
    // The cheap LOD ray must not claim the live water slot.
    vec3 cheap = materialReflection(p,vec3(0,0,-1),vec3(0));
    vec4 r = traceReflection(p,dir);
    vec4 t = vec4(0,1,0,2);
    if (change!=4 || gl_FragCoord.x>=9.0) // expose stale stamps on frame 16
        t = traceTransmission(p,vec3(0,0,-1),change!=3);
    gl_FragColor = vec4(r.r,t.g,t.a/4.0,r.a*cheap.g);
}
'''

# Compile the uncommon combinations too, especially undersides, which do
# not define the same depth/fog terms as topside screen water.
uniforms = '''
uniform sampler2D s_diffuse,s_normalmap,s_refract,s_refractdepth,s_reflect,s_reflectdepth;
uniform samplerCube s_reflectcube;
uniform mat4 m_view,m_projection,m_capturefix,m_capturefixrefl,m_capturedepthrefl;
uniform vec4 m_captureshift,m_captureshiftrefl;
uniform vec3 v_eyepos;
uniform float e_time;
#define r_glsl_turbscale_reflect 1
#define r_glsl_turbscale_refract 1
#define fog3(c) (c)
#define fog4blend(c) (c)
'''
for mode in ('SCREEN', 'SCREEN REFLECTCUBEMASK', 'UNDERWATER', 'LQWATER REFLECTCUBEMASK',
             'FTE_CAPTUREFIX FTE_CAPTUREFIX2 FTE_CAPTUREPARALLAX PARALLAX',
             'CHEAPLOD CHEAPLODMAP REFLECTCUBEMASK'):
    defines = '#version 130\n#define FRAGMENT_SHADER\n#define FTE_MATERIAL_RAYS\n#define DEPTH\n'
    defines += ''.join(f'#define {flag}\n' for flag in mode.split())
    temporal = defines.replace('#version 130', '#version 430 compatibility\n#define FTE_TEMPORAL_RAYS\n#define FTE_WATER_RAYS')
    for prefix in (defines, temporal):
        subprocess.run(['glslangValidator', '--stdin', '-S', 'frag'],
                       input=prefix+library+uniforms+water, text=True, check=True)
print('Water: screen +/- probe, underside, refraction-only, reused captures and LOD compiled')

fixture = r'''
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static float tree[2048*32][4];
static void triangle(int i, int tile, float z)
{
    float data[8][4] = {
        {-1,-1,z,tile}, {4,0,0,-1}, {0,4,0,0.5f},
        {0}, {0}, {0}, {-1,-1,-1,0}, {0,-1,-1,0}
    };
    memcpy(tree+204+3*i,data,3*sizeof(data[0]));
    memcpy(tree+219+5*i,data+3,5*sizeof(data[0]));
}

#ifndef TEMPORAL
// Overlapping sibling bounds force all nodes to be visited. The origin
// lies in each box but outside the triangle (x+y >= 1 at z=2).
static int overlap(int node, int first, int count)
{
    int end = node+2;
    tree[node][0]=tree[node][1]=-1;
    tree[node][2]=1;
    tree[node+1][0]=tree[node+1][1]=tree[node+1][2]=3;
    if (count==1)
        tree[node+1][3]=4*first+1;
    else {
        tree[node+1][3]=0;
        end=overlap(end,first,count/2);
        end=overlap(end,first+count/2,count/2);
    }
    tree[node][3]=end;
    return end;
}
#endif

static void texture(GLuint id, int unit, int side, int height, const float *pixels)
{
    glActiveTexture(GL_TEXTURE0+unit);
    glBindTexture(GL_TEXTURE_2D,id);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA32F,side,height,0,GL_RGBA,GL_FLOAT,pixels);
}

int main(void)
{
    EGLDisplay display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,NULL,NULL);
    assert(eglInitialize(display,NULL,NULL) && eglBindAPI(EGL_OPENGL_API));
    EGLConfig config;
    EGLint n, cfg[] = {EGL_SURFACE_TYPE,EGL_PBUFFER_BIT,EGL_RENDERABLE_TYPE,EGL_OPENGL_BIT,
                       EGL_RED_SIZE,8,EGL_GREEN_SIZE,8,EGL_BLUE_SIZE,8,EGL_ALPHA_SIZE,8,EGL_NONE};
    assert(eglChooseConfig(display,cfg,&config,1,&n) && n==1);
    EGLint dims[] = {EGL_WIDTH,16,EGL_HEIGHT,16,EGL_NONE};
    EGLSurface surface = eglCreatePbufferSurface(display,config,dims);
    EGLContext context = eglCreateContext(display,config,EGL_NO_CONTEXT,NULL);
    assert(eglMakeCurrent(display,surface,surface,context));
    GLchar src[65536], log[4096];
    GLint size = fread(src,1,sizeof(src),stdin), ok;
    assert(size>0 && size<(GLint)sizeof(src));
    const GLchar *source = src;
    GLuint shader = glCreateShader(GL_FRAGMENT_SHADER), program = glCreateProgram();
    glShaderSource(shader,1,&source,&size);
    glCompileShader(shader);
    glGetShaderiv(shader,GL_COMPILE_STATUS,&ok);
    if (!ok) { glGetShaderInfoLog(shader,sizeof(log),NULL,log); fprintf(stderr,"%s\n",log); return 1; }
    glAttachShader(program,shader);
    glLinkProgram(program);
    glGetProgramiv(program,GL_LINK_STATUS,&ok);
    if (!ok) { glGetProgramInfoLog(program,sizeof(log),NULL,log); fprintf(stderr,"%s\n",log); return 1; }
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program,"s_tree"),0);
    glUniform1i(glGetUniformLocation(program,"s_albedo"),1);
    glUniform1i(glGetUniformLocation(program,"s_refractdepth"),2);
    GLuint ids[3];
    glGenTextures(3,ids);
    float z[32] = {0.9898f,0,0,0, 0.9902f,0,0,0, 0.985f,0,0,0, 0.995f,0,0,0};
    memcpy(z+16,z,16*sizeof(float));
    texture(ids[2],2,4,2,z);
    float tiles[16] = {1,0,0,1, 0,1,0,1};
    texture(ids[1],1,2,2,tiles);
    tree[4][1]=0.5f; tree[5][0]=2; tree[5][2]=204; tree[29][3]=2; tree[30][3]=219;
    for (int i=198;i<204;i+=2) {
        tree[i][0]=tree[i][1]=tree[i][2]=-3;
        tree[i+1][0]=tree[i+1][1]=tree[i+1][2]=5;
        tree[i][3]=(i==200)?202:204;
    }
    tree[201][3]=1; tree[203][3]=4*1+3;
    triangle(0,-2,4); triangle(1,0,2); triangle(2,1,2); triangle(3,1,-2);
    triangle(4,0,2); tree[243][1]=1; tree[243][3]=0xff00ff;
#ifdef TEMPORAL
    GLuint buffers[2];
    unsigned words[16*16][2][5] = {0};
    glGenBuffers(2,buffers);
    for (int i=0;i<2;i++) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[i]);
        glBufferData(GL_SHADER_STORAGE_BUFFER,sizeof(words),words,GL_DYNAMIC_COPY);
    }
    tree[0][2]=tree[192][2]=-1;
    tree[3][2]=tree[195][2]=1;
    tree[193][0]=tree[194][1]=2;
    tree[191][0]=tree[191][1]=16;
    tree[196][0]=0.5f; tree[196][1]=0.99998f;
    tree[4][2]=1;
    for (int frame=1;frame<=16;frame++) {
        int change=frame==6 ? 1 : frame==8 ? 2 : frame==10 ? 3 : frame>=15 ? frame-11 : 0;
        int period=frame==1 || frame==12 || frame==15 ? 0 : frame<=5 ? 4 : 2;
        tree[191][2]=frame; tree[191][3]=period;
        // Jitter shifts the reprojected point out of bounds on frame 13.
        tree[193][3]=frame==13 ? 3 : 0;
        if (frame==14 || frame==15) { // refresh red with a slightly darker sample
            tiles[0]=frame==14 ? 0.9f : 1.0f;
            texture(ids[1],1,2,2,tiles);
        }
        texture(ids[0],0,2048,1,tree[0]);
        glUniform1i(glGetUniformLocation(program,"change"),change);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER,0,buffers[(frame-1)&1]);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER,1,buffers[frame&1]);
        glRectf(-1,-1,1,1);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT|GL_BUFFER_UPDATE_BARRIER_BIT);
        unsigned char pixels[256][4];
        glReadPixels(0,0,16,16,GL_RGBA,GL_UNSIGNED_BYTE,pixels);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[frame&1]);
        glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,0,sizeof(words),words);
        assert(glGetError()==GL_NO_ERROR);
        int reused[2]={0};
        for (int p=0;p<256;p++) {
            for (int layer=0;layer<2;layer++) {
                unsigned *r=words[p][layer];
                if (frame==15 && layer==1 && p%16<9) {
                    assert(r[0]<frame);
                    continue;
                }
                if (r[0]!=frame || (r[1]&3)!=(layer ? (change==3?3:2) : 1)) {
                    fprintf(stderr,"frame %d pixel %d layer %d stamp %u tag %08x dir %08x rg %08x ba %08x, rgba %d %d %d %d\n",
                        frame,p,layer,r[0],r[1],r[2],r[3],r[4],pixels[p][0],pixels[p][1],pixels[p][2],pixels[p][3]);
                    return 1;
                }
                unsigned age=(r[1]>>2)&3;
                assert(age<=(period ? period-1 : 0));
                if (frame==16) {
                    int x=p%16, y=p/16;
                    int valid=x<15 && y<15 && (!layer || x>=8);
                    assert((age!=0)==(valid && ((x/8)^(y/8))));
                }
                reused[layer]+=age!=0;
            }
            int red=frame==14 && !(words[p][0][1]&12) ? 121 : 128;
            assert(abs(pixels[p][0]-red)<=1 && pixels[p][1]==255 &&
                   abs(pixels[p][2]-(change==1 ? 159 : 128))<=1 && abs(pixels[p][3]-128)<=1);
        }
        if (frame==16) {
            assert(reused[0]==112 && reused[1]==56);
            continue;
        }
        int expected=(!period || frame==6 || frame==7 || frame==13) ? 0 : period==4 ? 192 : 128;
        assert(reused[0]==((frame==8 || frame==9) ? 0 : expected));
        assert(reused[1]==((frame==10 || frame==11) ? 0 : expected));
    }
    printf("Temporal: 1/4 and 1/2 scheduling, both layers, LOD isolation, reprojection, stale rejection, reset and accumulation passed\n");
#else
    for (int bounce=1; bounce<=2; bounce++) {
        tree[4][2]=bounce;
        texture(ids[0],0,2048,1,tree[0]);
        glRectf(-1,-1,1,1);
        unsigned char result[44];
        glReadPixels(0,0,11,1,GL_RGBA,GL_UNSIGNED_BYTE,result);
        assert(glGetError()==GL_NO_ERROR);
        int r=bounce==1?128:64, g=bounce==1?0:64;
        int expected[]={r,g,0,255, r/2,g/2,0,255, 0,0,64,255, 0,255,0,128, 0,0,0,0, 0,0,255,255, 255,0,0,255, 64,191,0,255,
                        255,128,64,64, 255,0,255,0, 255,255,255,0};
        for (int i=0;i<44;i++) if (abs(expected[i]-result[i])>1) {
            fprintf(stderr,"bounce %d pixel %d channel %d: got %d, expected %d\n",
                    bounce,i/4,i%4,result[i],expected[i]);
            return 1;
        }
    }
    for (int leaves=2048; leaves<=4096; leaves*=2) {
        memset(tree,0,sizeof(tree));
        int end = overlap(198,0,leaves);
        tree[5][2]=end;
        tree[30][3]=end+3*leaves;
        for (int i=0;i<leaves;i++) {
            float edges[3][4]={{2,2,2,0},{-3,0,0,0},{0,-3,0,0}};
            memcpy(tree+end+3*i,edges,sizeof(edges));
        }
        texture(ids[0],0,2048,32,tree[0]);
        glRectf(-1,-1,1,1);
        unsigned char pixel[4];
        glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,pixel);
        assert(glGetError()==GL_NO_ERROR);
        int exhausted = leaves==4096 ? 255 : 0;
        assert(pixel[0]==exhausted && pixel[1]==255-exhausted && pixel[2]==255-exhausted);
    }
    printf("%s: hit, miss, probe scale, exposure, transmission, second bounce, terrain, depth, ties, finite shadows, sky and walk limit passed\n",glGetString(GL_RENDERER));
#endif
    return 0;
}
'''
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / 'materials'
    for src, options in ((fragment, []), (temporal_fragment, ['-DTEMPORAL'])):
        subprocess.run(['cc', '-std=c11', '-Wall', '-Werror', *options, '-x', 'c', '-', '-lEGL', '-lGL', '-o', exe],
                       input=fixture, text=True, check=True)
        subprocess.run([exe], input=src, text=True, check=True)
