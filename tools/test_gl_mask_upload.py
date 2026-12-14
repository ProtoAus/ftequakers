#!/usr/bin/env python3
"""Compile and exercise the real OpenGL rolling mask eligibility and lifetime guards."""
import os
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / 'engine/gl/gl_draw.c').read_text()


def function(name):
    start = source.index(name)
    return source[start:source.index('\n}', start) + 2] + '\n'


probe = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
typedef bool qboolean;
typedef struct image {int flags, aliasof; unsigned num; const char *ident;} *texid_t;
enum { IF_SRGB = 2, RT_IMAGEFLAGS = 5, PTI_2D = 0, PTI_RGBA8 = 1, GL_RGBA8 = 8 };
struct pendingtextureinfo {
    int type, encoding, mipcount;
    struct { int width, height, depth; const void *data; } mip[1];
};
static struct { int gles; struct { int sizedformat; } formatinfo[2]; } gl_config;
static struct { int ival; } r_gl_maskupload = {1};
static int qglTexStorage2D = 1;
static unsigned gl_maskflags, gl_masknum;
static void qglDeleteTextures(int count, unsigned *p) {assert(count==1 && *p);}
'''
probe += function('static qboolean GL_IsSnowMask(')
probe += function('static qboolean GL_ReuseSnowMask(')
probe += function('void GL_DestroyTexture(')
probe += r'''
int main(void) {
    struct image image = {RT_IMAGEFLAGS, 0, 8, "ftesurf_snowmask2_rt"}, other=image;
    struct pendingtextureinfo mips = {PTI_2D, PTI_RGBA8, 1, {{128,64,1,"pixels"}}};
    gl_config.formatinfo[PTI_RGBA8].sizedformat = GL_RGBA8;
    assert(GL_IsSnowMask(&image,&mips));
    assert(!GL_ReuseSnowMask(&image,true));
    gl_masknum = image.num; gl_maskflags = image.flags;
    other.num = 42;
    assert(!GL_ReuseSnowMask(&other,true));
    GL_DestroyTexture(&other);
    assert(GL_ReuseSnowMask(&image,true));
    assert(!GL_ReuseSnowMask(&image,true));
    gl_masknum = image.num; r_gl_maskupload.ival = 0;
    assert(!GL_ReuseSnowMask(&image,true));
    r_gl_maskupload.ival = 1;
    gl_masknum = image.num; image.flags |= IF_SRGB;
    assert(!GL_ReuseSnowMask(&image,true));
    image.flags = RT_IMAGEFLAGS;
    #define REJECT(field,value) do { \
        field=value; gl_masknum=image.num; \
        assert(!GL_IsSnowMask(&image,&mips)); \
        assert(!GL_ReuseSnowMask(&image,false)); \
        assert(!gl_masknum); \
    } while (0)
    REJECT(image.aliasof,1); image.aliasof=0;
    REJECT(gl_config.gles,1); gl_config.gles=0;
    REJECT(qglTexStorage2D,0); qglTexStorage2D=1;
    REJECT(image.flags,1); image.flags=RT_IMAGEFLAGS;
    REJECT(gl_config.formatinfo[1].sizedformat,4); gl_config.formatinfo[1].sizedformat=GL_RGBA8;
    REJECT(mips.type,3); mips.type=PTI_2D;
    REJECT(mips.mipcount,2); mips.mipcount=1;
    REJECT(mips.encoding,0); mips.encoding=PTI_RGBA8;
    REJECT(mips.mip[0].width,64); mips.mip[0].width=128;
    REJECT(mips.mip[0].height,128); mips.mip[0].height=64;
    REJECT(mips.mip[0].depth,2); mips.mip[0].depth=1;
    REJECT(mips.mip[0].data,NULL); mips.mip[0].data="pixels";
    REJECT(image.ident,"ftesurf_snowmask_rt");
    REJECT(image.ident,NULL); image.ident="ftesurf_snowmask2_rt";
    assert(GL_IsSnowMask(&image,&mips));
    gl_masknum = image.num;
    GL_DestroyTexture(&image);
    assert(!image.num && !gl_masknum);
    image.num = 8; // a recycled GL name isn't proof of allocated storage
    assert(!GL_ReuseSnowMask(&image,true));
    puts("PASS snow mask selection, storage changes, cvar, deletion and GL name reuse");
}
'''
with tempfile.TemporaryDirectory(prefix='mask-upload-') as tmp:
    exe = Path(tmp) / 'probe'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c99', '-Wall', '-Werror',
                    '-x', 'c', '-', '-o', exe], input=probe, text=True, check=True)
    subprocess.run([exe], check=True)
