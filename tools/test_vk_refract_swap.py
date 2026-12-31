#!/usr/bin/env python3
"""FTESurf Patch 2460: Vulkan's main-view Refract copy trades the scene's resolve image with $currentrender.

Compiles the real VKBE_SwapCurrentRender and VKBE_RT_DropAlt against stand-ins and checks: the trade keeps every
framebuffer paired with the image it resolves into, a second trade restores the first pairing, a new $currentrender
generation or another owner remakes nothing it should not, each image keeps its own sampler, and every condition the
copy path still covers refuses the trade without touching anything."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

e = Path(__file__).resolve().parents[1] / 'engine'
be = (e / 'vk/vk_backend.c').read_text()


def function(text, name):
    start = text.index(name)
    return text[start:text.index('\n}', start)+2]+'\n'


tgen = function(be, 'static qboolean T_Gen_CurrentRender(qboolean screendepth)')
# The trade replaces only the copy, after the pass ended and before it resumes; a new copy image is resolvable.
assert tgen.index('vkCmdEndRenderPass(targ->cbuf);') < tgen.index('VKBE_SwapCurrentRender(targ, img, slot, resolved)') \
    < tgen.index('vkCmdCopyImage(') < tgen.index('vkCmdBeginRenderPass(targ->cbuf, &targ->restartinfo')
assert 'VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, tex->ident);\n\t\tvk_currentrender_gen++;' in tgen
assert 'VK_IMAGE_USAGE_TRANSFER_DST_BIT)' in be[be.index('#define VKBE_RT_INTERNAL_COLOUR_USAGE'):][:200]
gen = function(be, 'void VKBE_RT_Gen(')
assert gen.index('VKBE_RT_DropAlt(targ);') < gen.index('purge = VK_AtFrameEnd(VKBE_RT_Purge')
assert 'targ->colour.usage = colour_imginfo.usage;' in gen
assert 'vkDestroyFramebuffer(vk.device, targ->altframebuffer, vkallocationcb);' in function(be, 'void VKBE_RT_Destroy(')

code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef bool qboolean;
typedef uintptr_t VkImage, VkImageView, VkSampler, VkFramebuffer, VkRenderPass, VkDevice;
typedef unsigned int VkImageUsageFlags, VkFormat, VkImageLayout;
typedef int VkResult;
enum {VK_SUCCESS=0, VK_ERROR_OUT_OF_DEVICE_MEMORY=-2, VK_NULL_HANDLE=0, VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO=37};
enum {VK_IMAGE_USAGE_TRANSFER_SRC_BIT=1, VK_IMAGE_USAGE_TRANSFER_DST_BIT=2, VK_IMAGE_USAGE_SAMPLED_BIT=4, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT=16};
enum {VK_IMAGE_LAYOUT_UNDEFINED=0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL=5, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL=7};
typedef struct {int pool; unsigned offset;} vk_poolmem_t;
typedef struct {VkImage image; vk_poolmem_t mem; VkImageView view; VkSampler sampler; VkImageLayout layout;
	VkFormat vkformat; VkImageUsageFlags usage; uint32_t width, height;} vk_image_t;
typedef struct {int sType; const void *pNext; unsigned flags; VkRenderPass renderPass; unsigned attachmentCount;
	const VkImageView *pAttachments; uint32_t width, height, layers;} VkFramebufferCreateInfo;
typedef struct {VkRenderPass renderPass; VkFramebuffer framebuffer;} VkRenderPassBeginInfo;
struct vk_rendertarg {
	VkFramebuffer framebuffer; vk_image_t colour, depth, mscolour;
	VkFramebuffer altframebuffer; VkImageView altview; unsigned int altgen;
	uint32_t width, height, cubeface; qboolean externalimage; VkRenderPassBeginInfo restartinfo;
};
typedef struct image_s {int status;} *texid_t;
typedef struct {int ival;} cvar_t;
static struct {VkDevice device;} vk = {1};
static const void *vkallocationcb;
static struct {texid_t tex_currentrender, tex_directrender;} shaderstate;
static cvar_t vk_refract_swap = {1};
static qboolean primary = true;
static qboolean VKBE_RefractPrimaryView(void) {return primary;}
static unsigned int vk_currentrender_gen;
static struct vk_rendertarg *vk_currentrender_owner;
static VkFramebuffer nextfb = 1000, live[64], deferred[64];
static int nlive, ndeferred, failcreate;
static VkImageView fbviews[2000][3];
static VkResult vkCreateFramebuffer(VkDevice d, const VkFramebufferCreateInfo *ci, const void *a, VkFramebuffer *fb)
{
	assert(d == vk.device && ci->attachmentCount == 3 && ci->layers == 1 && ci->renderPass == 77);
	if (failcreate) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
	*fb = nextfb++;
	memcpy(fbviews[*fb], ci->pAttachments, sizeof(fbviews[0]));
	live[nlive++] = *fb;
	return VK_SUCCESS;
}
static void vkDestroyFramebuffer(VkDevice d, VkFramebuffer fb, const void *a) {(void)d; (void)fb; (void)a;}
static void *VK_AtFrameEnd(void (*f)(void *), void *data, size_t size)
{
	assert(!data && size == sizeof(VkFramebuffer)); (void)f;
	return &deferred[ndeferred++];
}
''' + function(be, 'static void VKBE_AltPurge(') + function(be, 'static void VKBE_RT_DropAlt(struct vk_rendertarg *targ)\n{') + function(
    be, 'static qboolean VKBE_SwapCurrentRender(') + r'''
static image_t_dummy;
#define RT (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT)
static void pairing(struct vk_rendertarg *t, vk_image_t *img)
{	// each framebuffer resolves into the image that holds its view
	assert(fbviews[t->framebuffer][0] == t->colour.view);
	assert(fbviews[t->altframebuffer][0] == img->view && t->altview == img->view);
	assert(fbviews[t->framebuffer][1] == t->depth.view && fbviews[t->altframebuffer][2] == t->mscolour.view);
	assert(t->restartinfo.framebuffer == t->framebuffer);
}
int main(void)
{
	struct image_s slotimage, other;
	texid_t *slot = &shaderstate.tex_currentrender, *direct = &shaderstate.tex_directrender;
	struct vk_rendertarg t = {0}, u = {0};
	vk_image_t img = {.image=11, .mem={1,0}, .view=12, .sampler=13, .vkformat=97, .usage=RT, .width=1920, .height=1080,
		.layout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
	VkFramebuffer first;
	shaderstate.tex_currentrender = &slotimage; shaderstate.tex_directrender = &other;
	t.colour = (vk_image_t){.image=21, .mem={2,0}, .view=22, .sampler=23, .vkformat=97, .usage=RT, .width=1920, .height=1080};
	t.depth.view = 31; t.mscolour.view = 41; t.framebuffer = 51; t.width = 1920; t.height = 1080;
	t.restartinfo.renderPass = 77; t.restartinfo.framebuffer = 51;
	fbviews[51][0] = 22; fbviews[51][1] = 31; fbviews[51][2] = 41;
	u = t; u.colour.image = 71; u.colour.view = 72; u.framebuffer = 52; u.restartinfo.framebuffer = 52;
	fbviews[52][0] = 72; fbviews[52][1] = 31; fbviews[52][2] = 41;
	vk_currentrender_gen = 1;

	// every condition the copy path covers refuses, before touching anything
#define REFUSE(field, bad) do {typeof(field) old = field; field = bad; \
	assert(!VKBE_SwapCurrentRender(&t, &img, slot, true)); field = old; \
	assert(t.framebuffer == 51 && t.colour.image == 21 && img.image == 11 && !t.altframebuffer && !vk_currentrender_owner);} while (0)
	assert(!VKBE_SwapCurrentRender(&t, &img, slot, false));
	assert(!VKBE_SwapCurrentRender(&t, &img, direct, true));
	REFUSE(vk_refract_swap.ival, 0); REFUSE(primary, false); REFUSE(t.cubeface, 1); REFUSE(t.externalimage, true);
	REFUSE(t.framebuffer, 0); REFUSE(t.restartinfo.renderPass, 0); REFUSE(img.usage, RT & ~VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
	REFUSE(t.colour.usage, RT & ~VK_IMAGE_USAGE_TRANSFER_DST_BIT); REFUSE(img.vkformat, 98); REFUSE(img.width, 1280);
	REFUSE(img.height, 720); REFUSE(img.image, 0); REFUSE(img.view, 0); REFUSE(t.colour.view, 0);
	REFUSE(t.depth.view, 0); REFUSE(t.mscolour.view, 0);
	assert(nlive == 0 && ndeferred == 0);
	failcreate = 1;
	assert(!VKBE_SwapCurrentRender(&t, &img, slot, true) && t.framebuffer == 51 && !t.altframebuffer && img.image == 11);
	failcreate = 0;
	vk_currentrender_owner = NULL;

	// first trade: the resolve just written (21) becomes the copy; the pass resumes into the old copy (11)
	assert(VKBE_SwapCurrentRender(&t, &img, slot, true));
	assert(vk_currentrender_owner == &t && nlive == 1 && t.altgen == 1);
	first = live[0];
	assert(img.image == 21 && img.view == 22 && img.mem.pool == 2 && img.sampler == 13 && img.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	assert(t.colour.image == 11 && t.colour.view == 12 && t.colour.mem.pool == 1 && t.colour.sampler == 23 && t.framebuffer == first);
	assert(t.altframebuffer == 51);
	pairing(&t, &img);
	// second trade restores the first pairing and makes no framebuffer
	assert(VKBE_SwapCurrentRender(&t, &img, slot, true) && nlive == 1 && ndeferred == 0);
	assert(img.image == 11 && t.colour.image == 21 && t.framebuffer == 51 && t.altframebuffer == first);
	pairing(&t, &img);
	for (int i = 0; i < 9; i++) {assert(VKBE_SwapCurrentRender(&t, &img, slot, true)); pairing(&t, &img);}
	assert(nlive == 1 && ndeferred == 0);

	// another scene target only copies while this one owns the trade
	assert(!VKBE_SwapCurrentRender(&u, &img, slot, true) && u.framebuffer == 52 && !u.altframebuffer);

	// a new $currentrender image (resize): new generation, the old alternate goes at frame end, a new one is made
	{
		VkFramebuffer oldalt = t.altframebuffer;
		img.image = 61; img.view = 62; vk_currentrender_gen++;
		assert(VKBE_SwapCurrentRender(&t, &img, slot, true));
		assert(ndeferred == 1 && deferred[0] == oldalt && nlive == 2 && t.altgen == 2);
		assert(img.image != 61 && t.colour.image == 61);
		pairing(&t, &img);
	}
	// a recreated image whose view reuses the old handle value: only the generation tells them apart
	{
		VkFramebuffer oldalt = t.altframebuffer;
		int made = nlive, gone = ndeferred;
		assert(t.altview == img.view);
		img.image = 91; vk_currentrender_gen++;
		assert(VKBE_SwapCurrentRender(&t, &img, slot, true));
		assert(ndeferred == gone + 1 && deferred[gone] == oldalt && nlive == made + 1 && t.altgen == 3 && t.colour.image == 91);
		pairing(&t, &img);
	}
	// the owner's target is remade or destroyed: its alternate is dropped and another target may trade
	VKBE_RT_DropAlt(&t);
	assert(!t.altframebuffer && !t.altview && !t.altgen && !vk_currentrender_owner && ndeferred == 3);
	assert(VKBE_SwapCurrentRender(&u, &img, slot, true) && vk_currentrender_owner == &u);
	pairing(&u, &img);
	puts("PASS: refusals, pairing, round trip, single owner, regeneration (also with a reused view handle) and drop");
	return 0;
}
'''
code = code.replace('static image_t_dummy;\n', '')
if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'swap'
        subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', '-Wall', '-Werror', '-Wno-unused-variable',
                        '-x', 'c', '-', '-o', exe], input=code, text=True, check=True)
        subprocess.run([exe], check=True)
