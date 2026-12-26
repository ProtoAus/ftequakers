#!/usr/bin/env python3
"""Drive VK_LoadTextureMips with delayed upload completion and a failing fake driver.

CPATH=<Vulkan SDK include> python3 tools/test_vk_texture_stage.py
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

engine = Path(__file__).resolve().parents[1] / 'engine'
source = (engine / 'vk/vk_init.c').read_text()


def section(start, end):
    pos = source.index(start)
    return source[pos:source.index(end, pos)]


fixture = r'''
#include "quakedef.h"
#include "vkrenderer.h"
#include <assert.h>
#include <stdlib.h>
#undef vk
#define vk mock_device
static struct vulkaninfo_s mock_device;
#undef Z_Malloc
#define Z_Malloc(n) calloc(1,n)
#define DebugSetName(...) ((void)0)
#define Con_Printf(...) ((void)0)
#define VK_LoadDepthTarget(...) false
#define VK_AtFrameEnd(...) abort()
#define VK_BlockAlloc(...) false	// as with vk_memblocks 0; tools/test_vk_memblocks.py has the blocks
#define VK_ReleasePoolMemory(mem) abort()
#define VKBE_RT2D_Forget(tex) ((void)0)
#define VK_CreateSampler(flags,img) ((img)->sampler=(VkSampler)1)
static int images;
static vk_image_t new_image(unsigned w, unsigned h, unsigned layers, unsigned levels, unsigned encoding, unsigned type) {
    vk_image_t t = {0};
    t.width=w; t.height=h; t.type=type; t.layers=layers; t.mipcount=levels; t.encoding=encoding;
    t.image=(VkImage)(uintptr_t)++images; t.mem.memory=(VkDeviceMemory)1; t.view=(VkImageView)1;
    return t;
}
#define VK_CreateTexture2DArray(w,h,l,m,e,t,usage,name) new_image(w,h,l,m,e,t)
#define VK_DestroyVkTexture(t) do { assert((t)->image && images>0); --images; } while(0)
void VK_DestroyTexture(texid_t tex) {
    if(tex->vkimage) { VK_DestroyVkTexture(tex->vkimage); free(tex->vkimage); tex->vkimage=NULL; }
}
void Image_BlockSizeForEncoding(uploadfmt_t e, unsigned *n, unsigned *x, unsigned *y, unsigned *z) {
    assert(e==PTI_RGBA8); *n=4; *x=*y=*z=1;
}

static int fail, buffers, allocations, maps, created, barriers, copies, submits;
static size_t requested, pad;
static VkResult create_buffer(const VkBufferCreateInfo *b, VkBuffer *out) {
    if(fail==1) { *out=(VkBuffer)1; return VK_ERROR_OUT_OF_HOST_MEMORY; }
    assert(b->usage==VK_BUFFER_USAGE_TRANSFER_SRC_BIT && b->size);
    requested=b->size; *out=(VkBuffer)malloc(1); ++buffers; ++created; return VK_SUCCESS;
}
static VkResult allocate(const VkMemoryAllocateInfo *a, VkDeviceMemory *out) {
    if(fail==3) { *out=(VkDeviceMemory)1; return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
    assert(a->memoryTypeIndex==1 && a->allocationSize==requested+pad);
    *out=(VkDeviceMemory)malloc(a->allocationSize); ++allocations; return VK_SUCCESS;
}
static VkResult map(VkDeviceMemory mem, size_t n, void **out) {
    if(fail==5) { *out=(void *)1; return VK_ERROR_MEMORY_MAP_FAILED; }
    assert(n==requested); *out=(void *)mem; ++maps; return VK_SUCCESS;
}
#define vkCreateBuffer(d,b,c,o) create_buffer(b,o)
#define vkGetBufferMemoryRequirements(d,b,r) do { (r)->size=requested+pad; (r)->memoryTypeBits=fail==2?1:3; } while(0)
#define vkAllocateMemory(d,a,c,o) allocate(a,o)
#define vkBindBufferMemory(...) (fail==4 ? VK_ERROR_DEVICE_LOST : VK_SUCCESS)
#define vkMapMemory(d,m,o,n,f,p) map(m,n,p)
#define vkUnmapMemory(d,m) do { assert((m) && maps>0); --maps; } while(0)
#define vkDestroyBuffer(d,b,c) do { free((void *)(b)); --buffers; } while(0)
#define vkFreeMemory(d,m,c) do { free((void *)(m)); --allocations; } while(0)
static struct vk_fencework *pending[128];
void *VK_FencedBegin(void (*done)(void *), size_t sz) {
    struct vk_fencework *w=calloc(1,sz); w->Passed=done; w->cbuf=(VkCommandBuffer)w; return w;
}
void VK_FencedSubmit(void *p) { pending[submits++]=p; }
static void finish(int i) {
    struct vk_fencework *w=pending[i]; assert(w); w->Passed(w); free(w); pending[i]=NULL;
}
static void barrier(VkCommandBuffer cmd, VkPipelineStageFlags src, const VkImageMemoryBarrier *b) {
    assert(cmd && b->subresourceRange.layerCount && b->subresourceRange.levelCount);
    if(b->newLayout==VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
        assert(b->dstAccessMask==VK_ACCESS_TRANSFER_WRITE_BIT);
        if(b->srcAccessMask) {
            assert(b->srcAccessMask==(VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_TRANSFER_WRITE_BIT));
            assert(src==(VK_PIPELINE_STAGE_VERTEX_SHADER_BIT|VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT));
        } else assert(src==VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
    } else assert(b->newLayout==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    ++barriers;
}
#define vkCmdPipelineBarrier(cmd,src,dst,f,n,p,u,q,t,r) barrier(cmd,src,r)
#define vkCmdCopyBufferToImage(cmd,b,img,l,n,r) do { assert((cmd) && (b) && (img) && !(r)->bufferOffset); ++copies; } while(0)
''' + section('uint32_t vk_find_memory_try(', 'uint32_t vk_find_memory_require(') + section(
    '#define VK_SMALL_TEXTURE_UPLOAD', 'qboolean VK_RenderTargets3DSupported(') + section(
    'qboolean VK_LoadTextureMips (', 'void    VK_DestroyTexture') + r'''
static image_t tex;
static unsigned char pixels[1024*1024*4];
static int send_atlas(unsigned char byte) {
    struct pendingtextureinfo m={0};
    m.type=PTI_2D; m.encoding=PTI_RGBA8; m.mipcount=1;
    m.mip[0].width=m.mip[0].height=1024; m.mip[0].depth=1;
    m.mip[0].data=pixels; memset(pixels,byte,sizeof(pixels));
    return VK_LoadTextureMips(&tex,&m);
}
static int send_mask(unsigned width, unsigned char byte) {
    struct pendingtextureinfo m={0};
    m.type=PTI_2D; m.encoding=PTI_RGBA8; m.mipcount=1;
    m.mip[0].width=width; m.mip[0].height=64; m.mip[0].depth=1;
    m.mip[0].data=pixels; memset(pixels,byte,4*width*64);
    return VK_LoadTextureMips(&tex,&m);
}
static struct texturestage *stage(int i) { return &((struct texturefence *)pending[i])->stage; }
static void clear(void) {
    assert(barriers==submits*2 && copies==submits);
    for(int i=0;i<submits;i++) if(pending[i]) finish(i);
    VK_DestroyTexture(&tex); VK_FreeTextureStages();
    assert(!maps && !allocations && !images && !buffers && !mask_stages.available && !mask_stages.allocated);
    assert(!atlas_stages.available && !atlas_stages.allocated);
    barriers=copies=submits=0;
}
int main(void) {
    vk.memory_properties.memoryTypes[0].propertyFlags=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    vk.memory_properties.memoryTypes[1].propertyFlags=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    assert(send_mask(128,0)); assert(!stage(0)->mapped && !maps); finish(0);
    vk_image_t *old=tex.vkimage;
    for(fail=1;fail<=5;fail++) {
        assert(!send_mask(128,0) && !send_mask(64,0));
        assert(tex.vkimage==old && images==1 && submits==1 && barriers==2 && !buffers && !allocations && !maps);
    }
    fail=0;
    for(int i=1;i<=5;i++) assert(send_mask(128,i));
    assert(!stage(5)->mapped && buffers==5 && maps==4 && !mask_stages.available);
    for(int i=1;i<=4;i++) {
        unsigned char *p=stage(i)->mapped;
        assert(p && p[0]==i && p[32767]==i);
    }
    void *second=stage(2)->mapped; int before=created;
    finish(2); assert(send_mask(128,6));
    assert(stage(6)->mapped==second && !memcmp(second,pixels,32768) && created==before);
    assert(*(unsigned char *)stage(1)->mapped==1);
    for(int i=1;i<=6;i++) if(pending[i]) finish(i);
    assert(mask_stages.available==4 && maps==4);
    assert(send_mask(256,7) && send_mask(256,8));
    assert(stage(8)->mapped && maps==4 && mask_stages.available==3);
    finish(7); finish(8);
    assert(send_atlas(9) && !stage(9)->mapped); finish(9);
    for(int i=10;i<=12;i++) assert(send_atlas(i));
    assert(!stage(12)->mapped && atlas_stages.allocated==2 && !atlas_stages.available);
    assert(mask_stages.available==4 && maps==6);
    void *second_atlas=stage(11)->mapped; before=created;
    finish(11); assert(send_atlas(13));
    assert(stage(13)->mapped==second_atlas && created==before && !memcmp(second_atlas,pixels,sizeof(pixels)));
    assert(((unsigned char *)stage(10)->mapped)[sizeof(pixels)-1]==10);
    assert(atlas_requests==4 && atlas_hits==1);
    finish(10); finish(12); finish(13);
    assert(send_mask(128,14) && send_mask(128,15));
    assert(atlas_stages.available==2 && mask_stages.available==3);
    clear();
    pad=256; assert(send_atlas(1) && send_atlas(2));
    assert(!maps && !stage(1)->mapped); clear(); pad=0;
    assert(send_mask(257,1) && send_mask(257,2));
    assert(!maps && !stage(1)->mapped); clear();
    pad=64*1024;
    assert(send_mask(128,1) && send_mask(128,2));
    assert(!maps && !stage(1)->mapped); clear();
    puts("PASS: masks + atlases, live bytes, out-of-order fences, independent pool limits, growth, failed uploads and shutdown");
    return 0;
}
'''

if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'texture-stage'
        includes = ['-I' + str(engine / sub) for sub in ('client', 'common', 'gl', 'server', 'vk', 'qclib', 'd3d')]
        subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', '-DVKQUAKE', '-DMULTITHREAD',
                        '-DCONFIG_FILE_NAME=config_fteqw.h', '-Wall', '-Werror', '-Wno-missing-field-initializers',
                        *includes, '-x', 'c', '-', '-o', exe, '-lm'], input=fixture, text=True, check=True)
        subprocess.run([exe], check=True)
