/*
Copyright (C) 1997-2001 Id Software, Inc.

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

*/
// gl_bloom.c: 2D lighting post process effect


/*
Legacy bloom (non-Source, or r_bloom_source 0):
bloom is basically smudging.
screen is nearest-downsampled to some usable scale and filtered to remove low-value light (this is what stops non-bright stuff from blooming)
this filtered image is then downsized multiple times
the downsized image is then blured 
the downsized images are then blured horizontally, and then vertically.
final pass simply adds each blured level to the original image.
all samples are then added together for final rendering (with some kind of tone mapping if you want proper hdr).

note: the horizontal/vertical bluring is a guassian filter
note: bloom comes from the fact that the most downsampled image doesn't have too many pixels. the pixels that it does have are spread over a large area.

http://prideout.net/archive/bloom/ contains some sample code
*/


//http://www.quakesrc.org/forums/viewtopic.php?t=4340&start=0

#include "quakedef.h"

#if defined(GLQUAKE) || defined(VKQUAKE)
#include "shader.h"
#include "glquake.h"
#include "gl_draw.h"

cvar_t		r_bloom = CVARAFD("r_bloom", "-1", "gl_bloom", CVAR_ARCHIVE, "Bloom: -1 uses the renderer default (on in OpenGL and Vulkan beta). 0 disables it; 0 to 1 controls the amount.");
static cvar_t r_bloom_source = CVARD("r_bloom_source", "1", "Use the map's Source bloom rules. 0 uses the old threshold and stacked blur instead.");
cvar_t		r_bloom_mapscale = CVARD("r_bloom_mapscale", "1", "Set by the game; leave it alone. Remembers the map's own glow strength.");
cvar_t		r_bloom_retain = CVARD("r_bloom_retain", "1", "How much of the regular scene to retain when bloom is active.");
cvar_t		r_bloom_filter = CVARD("r_bloom_filter", "0.7 0.7 0.7", "Controls how bright the image must get before it will bloom (3 separate values, in RGB order).");
static cvar_t	r_bloom_luma = CVARD("r_bloom_luma", "1", "Filter bloom by luminance to preserve hue. 0 uses the legacy per-channel cut.");
cvar_t		r_bloom_size = CVARD("r_bloom_size", "4", "Target bloom kernel size (assuming a video width of 320).");
cvar_t		r_bloom_downsize = CVARD("r_bloom_downsize", "0", "Technically more correct with a value of 1, but you probably won't notice.");
cvar_t		r_bloom_initialscale = CVARD("r_bloom_initialscale", "1", "Initial scaling factor for bloom. should be either 1 or 0.5");

static shader_t *bloomfilter;
static shader_t *bloomrescale;
static shader_t *bloomblur;
static shader_t *bloomfinal;

#define MAXLEVELS 16
texid_t pingtex[2][MAXLEVELS];
fbostate_t fbo_bloom;
static int scrwidth, scrheight;
static qboolean sourcepass;
static int texwidth[MAXLEVELS], texheight[MAXLEVELS];


static void R_InitBloomTextures(void)
{
	int i;

	bloomfilter = NULL;
	bloomblur = NULL;
	bloomfinal = NULL;
	scrwidth = 0, scrheight = 0;

	for (i = 0; i < MAXLEVELS; i++)
	{
		pingtex[0][i] = r_nulltex;
		pingtex[1][i] = r_nulltex;
	}
}
void R_BloomRegister(void)
{
	Cvar_Register (&r_bloom, "bloom");
	Cvar_Register (&r_bloom_source, "bloom");
	Cvar_Register (&r_bloom_mapscale, "bloom");	//FTESurf Patch 1723
	Cvar_Register (&r_bloom_retain, "bloom");
	Cvar_Register (&r_bloom_filter, "bloom");
	Cvar_Register (&r_bloom_luma, "bloom");
	Cvar_Register (&r_bloom_size, "bloom");
	Cvar_Register (&r_bloom_downsize, "bloom");
	Cvar_Register (&r_bloom_initialscale, "bloom");
}
// Patch 2403. Legacy Quake bloom still owns the filter, size and pyramid controls.
qboolean R_SourceBloom(void)
{
	return r_bloom_source.ival && cl.worldmodel && (cl.worldmodel->engineflags & MDLF_SOURCEBSP);
}

// Source uses just the first, quarter-size level. Legacy continues doubling
// the blur footprint until it covers the requested pixels.
static int R_BloomLevels(void)
{
	int levels = 0, targetpixels;
	if (sourcepass)
		return 1;
	targetpixels = r_bloom_size.value * vid.pixelwidth / 320;
	targetpixels *= r_bloom_initialscale.value;
	while (levels < MAXLEVELS && (1 << levels) < targetpixels)
		levels++;
	return levels;
}

static float R_SourceBloomGain(void)
{
	extern int host_framecount;
	extern cvar_t r_capturelog;
	static quint64_t serial;
	static int lastframe = -1;
	static float scale = 1;
	float gain, target = bound(0, r_bloom_mapscale.value, 64);
	if (serial != r_map_serial)
	{
		serial = r_map_serial;
		scale = 1;
		lastframe = -1;
	}
	// GetBloomAmount: ease the controller by 5% per frame, not once per eye.
	if (lastframe != host_framecount)
	{
		lastframe = host_framecount;
		scale += (target - scale) * 0.05f;
		if (fabsf(scale - target) < 0.0001f)
			scale = target;
	}
	gain = scale * (r_bloom.value == -1 ? 1 : bound(0, r_bloom.value, 1));
	if (!(cl.worldmodel->engineflags & MDLF_SOURCEHDR))
		gain *= 0.3f;	// HDR available, but drawing LDR
	if (r_capturelog.ival && !r_refdef.recurse)
		Con_Printf("[capture] Source bloom %ix%i map %g gain %g\n", texwidth[0], texheight[0], target, gain);
	return gain;
}

static void R_SetupBloomTextures(int w, int h)
{
	int i, j;
	qboolean css = R_SourceBloom();
	if (w == scrwidth && h == scrheight && css == sourcepass && !r_bloom_initialscale.modified)
		return;
	r_bloom_initialscale.modified = false;
	sourcepass = css;
	scrwidth = w;
	scrheight = h;
	w *= css ? 0.25f : r_bloom_initialscale.value;
	h *= css ? 0.25f : r_bloom_initialscale.value;
	for (i = 0; i < MAXLEVELS; i++)
	{
		/*I'm paranoid*/
		if (w < 4)
			w = 4;
		if (h < 4)
			h = 4;

		texwidth[i] = w;
		texheight[i] = h;

		w /= 2;
		h /= 2;
	}

	/*destroy textures for each level, to ensure they're created fresh as needed*/
	for (j = 0; j < MAXLEVELS; j++)
	{
		for (i = 0; i < 2; i++)
		{
			if (TEXVALID(pingtex[i][j]))
				Image_UnloadTexture(pingtex[i][j]);
			pingtex[i][j] = r_nulltex;
		}
	}


	if (css)
	{
		bloomfilter = R_RegisterShader("source_bloom_filter", SUF_NONE,
			"{ cull none program source_bloom_filter { map $sourcecolour } }");
		bloomblur = R_RegisterShader("source_bloom_blur", SUF_NONE,
			"{ cull none program source_bloom_blur { map $sourcecolour } }");
		bloomfinal = R_RegisterShader("source_bloom_add", SUF_NONE,
			"{ cull none program source_bloom_add { map $sourcecolour } { map $diffuse } }");
		return;
	}
	bloomfilter = R_RegisterShader("bloom_filter", SUF_NONE,
		"{\n"
			"cull none\n"
			"program bloom_filter\n"
			"{\n"
				"map $sourcecolour\n"
			"}\n"
		"}\n");
	bloomrescale = R_RegisterShader("bloom_rescale", SUF_NONE,
		"{\n"
			"cull none\n"
			"program default2d\n"
			"{\n"
				"map $sourcecolour\n"
			"}\n"
		"}\n");
	bloomblur = R_RegisterShader("bloom_blur", SUF_NONE,
		"{\n"
			"cull none\n"
			"program bloom_blur\n"
			"{\n"
				"map $sourcecolour\n"
			"}\n"
		"}\n");
	bloomfinal = R_RegisterShader("bloom_final", SUF_NONE,
		"{\n"
			"cull none\n"
			"program bloom_final\n"
			"{\n"
				"map $sourcecolour\n"
			"}\n"
			"{\n"
				"map $diffuse\n"
			"}\n"
			"{\n"
				"map $loweroverlay\n"
			"}\n"
			"{\n"
				"map $upperoverlay\n"
			"}\n"
		"}\n");
}
qboolean R_CanBloom(void)
{
	extern cvar_t r_source_fullfx_active;	// Patch 2394: OpenGL's default too
	extern cvar_t r_fullbright;
	if (R_SourceBloom() && (!(cl.worldmodel->engineflags & (MDLF_SOURCEHASHDR|MDLF_SOURCEHDR)) || r_fullbright.ival == 1))
		return false;
	if (r_bloom.value == -1 ? !r_source_fullfx_active.ival : r_bloom.value <= 0)
		return false;
	switch(qrenderer)
	{
#ifdef GLQUAKE
	case QR_OPENGL:
		if (!gl_config.ext_framebuffer_objects)
			return false;
		if (!gl_config.arb_shader_objects)
			return false;
		if (!sh_config.texture_non_power_of_two_pic)
			return false;
		break;
#endif
#ifdef VKQUAKE
	case QR_VULKAN:
		break;
#endif
	default:
		return false;
	}

	return true;
}

#ifdef VKQUAKE
#include "../vk/vkrenderer.h"
struct vk_rendertarg vk_rt_bloom[2][MAXLEVELS], vk_rt_filter;
static struct vk_rendertarg vk_rt_bloom_downsample[MAXLEVELS];
static VkExtent2D vk_bloom_rgba8_extent;

static void VK_BloomScratchGen(struct vk_rendertarg *targ, int level, unsigned int rpassflags)
{
	targ->rpassflags = rpassflags;
	VKBE_RT_Gen(targ, NULL, texwidth[level], texheight[level], false, RT_IMAGEFLAGS);
}

shader_t *VK_PrepareBloom(texid_t source)
{
	int i;
	unsigned int scratchflags;
	texid_t intex;
	int levels;
	vec3_t saved;
	VectorCopy(r_worldentity.glowmod, saved);

	// Bloom shutdown resets bloomfilter, so re-query capabilities after renderer restart.
	if (!bloomfilter)
		vk_bloom_rgba8_extent = VKBE_RT_RGBA8Extent();
	/*Bloom resolution is based on scene pixels, not the logical 2D rect.*/
	R_SetupBloomTextures(source->width, source->height);
	levels = R_BloomLevels();
	// Match GL's linear RGBA8 for the whole chain, or retain the old format if the largest level cannot use it.
	scratchflags = (uint32_t)texwidth[0] <= vk_bloom_rgba8_extent.width &&
		(uint32_t)texheight[0] <= vk_bloom_rgba8_extent.height ? RP_RGBA8 : 0;

	if (R2D_Flush)
		R2D_Flush();
	/*filter the screen into a downscaled image*/
	VK_BloomScratchGen(&vk_rt_filter, 0, scratchflags);
	VKBE_RT_Begin(&vk_rt_filter);
	vk.sourcecolour = source;
	if (sourcepass)
	{
		VectorSet(r_worldentity.glowmod, 1.0f/source->width, 1.0f/source->height, 1);
		BE_SelectEntity(&r_worldentity);
	}
	R2D_ScalePic(0, 0, vid.width, vid.height, bloomfilter);
	VKBE_RT_End(&vk_rt_filter);
	intex = &vk_rt_filter.q_colour;

	for (i = 0; i < levels; i++)
	{
		// Match the optional GL downsample of the preceding blurred level.
		if (i > 0 && r_bloom_downsize.ival)
		{
			struct vk_rendertarg *downsample = &vk_rt_bloom_downsample[i];
			VK_BloomScratchGen(downsample, i, scratchflags);
			VKBE_RT_Begin(downsample);
			vk.sourcecolour = intex;
			R2D_ScalePic(0, 0, vid.width, vid.height, bloomrescale);
			VKBE_RT_End(downsample);
			intex = &downsample->q_colour;
			r_worldentity.glowmod[0] = 1.0 / intex->width;
		}
		else
			r_worldentity.glowmod[0] = (sourcepass ? 1.0 : 2.0) / intex->width;

		r_worldentity.glowmod[1] = 0;

		VK_BloomScratchGen(&vk_rt_bloom[1][i], i, scratchflags);
		VKBE_RT_Begin(&vk_rt_bloom[1][i]);
		vk.sourcecolour = intex;
		BE_SelectEntity(&r_worldentity);
		R2D_ScalePic(0, 0, vid.width, vid.height, bloomblur);
		VKBE_RT_End(&vk_rt_bloom[1][i]);

		r_worldentity.glowmod[0] = 0;
		r_worldentity.glowmod[1] = 1.0 / (sourcepass ? texwidth[i] : texheight[i]);
		if (sourcepass)
			r_worldentity.glowmod[2] = R_SourceBloomGain();

		VK_BloomScratchGen(&vk_rt_bloom[0][i], i, scratchflags);
		VKBE_RT_Begin(&vk_rt_bloom[0][i]);
		vk.sourcecolour = &vk_rt_bloom[1][i].q_colour;
		BE_SelectEntity(&r_worldentity);
		R2D_ScalePic(0, 0, vid.width, vid.height, bloomblur);
		VKBE_RT_End(&vk_rt_bloom[0][i]);

		intex = &vk_rt_bloom[0][i].q_colour;
	}
	VectorCopy(saved, r_worldentity.glowmod);
	BE_SelectEntity(&r_worldentity);

	/* The caller composites before grading for Source, last for legacy. */
	bloomfinal->defaulttextures->base			= intex;
	bloomfinal->defaulttextures->loweroverlay	= (i >= 2)?&vk_rt_bloom[0][i-2].q_colour:0;
	bloomfinal->defaulttextures->upperoverlay	= (i >= 3)?&vk_rt_bloom[0][i-3].q_colour:0;
	vk.sourcecolour = source;
	return bloomfinal;
}
void VK_R_BloomShutdown(void)
{
	int i;
	for (i = 0; i < MAXLEVELS; i++)
	{
		VKBE_RT_Gen(&vk_rt_bloom[0][i], NULL, 0, 0, false, RT_IMAGEFLAGS);
		VKBE_RT_Gen(&vk_rt_bloom[1][i], NULL, 0, 0, false, RT_IMAGEFLAGS);
		VKBE_RT_Gen(&vk_rt_bloom_downsample[i], NULL, 0, 0, false, RT_IMAGEFLAGS);
	}
	VKBE_RT_Gen(&vk_rt_filter, NULL, 0, 0, false, RT_IMAGEFLAGS);

	R_InitBloomTextures();
}
#endif
#ifdef GLQUAKE
shader_t *R_PrepareBloom(texid_t source)
{
	int i;
	int oldfbo = 0;
	texid_t intex;
	int levels;
	char name[64];
	vec3_t saved;
	VectorCopy(r_worldentity.glowmod, saved);
	if (R_SourceBloom())
		R_SetupBloomTextures(source->width, source->height);
	else
		R_SetupBloomTextures(r_refdef.pxrect.width, r_refdef.pxrect.height);
	levels = R_BloomLevels();

	/*filter the screen into a downscaled image*/
	if (!TEXVALID(pingtex[0][0]))
	{
		sprintf(name, "***bloom*%c*%i***", 'a'+0, 0);
		TEXASSIGN(pingtex[0][0], Image_CreateTexture(name, NULL, IF_CLAMP|IF_NOMIPMAP|IF_NOPICMIP|IF_LINEAR|IF_NOPURGE));
		Image_Upload(pingtex[0][0], PTI_RGBA8, NULL, NULL, texwidth[0], texheight[0], 1, IF_CLAMP|IF_NOMIPMAP|IF_NOPICMIP|IF_LINEAR|IF_NOSRGB);
	}

	if (R2D_Flush)
		R2D_Flush();

	oldfbo = GLBE_FBO_Update(&fbo_bloom, 0, &pingtex[0][0], 1, r_nulltex, 0, 0, 0);
	GLBE_FBO_Sources(source, r_nulltex);
	qglViewport (0, 0, texwidth[0], texheight[0]);
	if (sourcepass)
	{
		VectorSet(r_worldentity.glowmod, 1.0f/source->width, 1.0f/source->height, 1);
		BE_SelectEntity(&r_worldentity);
	}
	R2D_ScalePic(0, vid.height, vid.width, -(int)vid.height, bloomfilter);

	if (R2D_Flush)
		R2D_Flush();

	intex = pingtex[0][0];

	for (i = 0; i < levels; i++)
	{
		/*create any textures if they're not valid yet*/
		if (!TEXVALID(pingtex[0][i]))
		{
			sprintf(name, "***bloom*%c*%i***", 'a'+0, i);
			TEXASSIGN(pingtex[0][i], Image_CreateTexture(name, NULL, IF_CLAMP|IF_NOMIPMAP|IF_NOPICMIP|IF_LINEAR|IF_NOPURGE));
			Image_Upload(pingtex[0][i], PTI_RGBA8, NULL, NULL, texwidth[i], texheight[i], 1, IF_CLAMP|IF_NOMIPMAP|IF_NOPICMIP|IF_LINEAR|IF_NOSRGB);
		}
		if (!TEXVALID(pingtex[1][i]))
		{
			sprintf(name, "***bloom*%c*%i***", 'a'+1, i);
			TEXASSIGN(pingtex[1][i], Image_CreateTexture(name, NULL, IF_CLAMP|IF_NOMIPMAP|IF_NOPICMIP|IF_LINEAR|IF_NOPURGE));
			Image_Upload(pingtex[1][i], PTI_RGBA8, NULL, NULL, texwidth[i], texheight[i], 1, IF_CLAMP|IF_NOMIPMAP|IF_NOPICMIP|IF_LINEAR|IF_NOSRGB);
		}

		if (R2D_Flush)
			R2D_Flush();
		//downsize the blur, for added accuracy
		if (i > 0 && r_bloom_downsize.ival)
		{
			/*simple downscale that multiple times*/
			GLBE_FBO_Update(&fbo_bloom, 0, &pingtex[0][i], 1, r_nulltex, 0, 0, 0);
			GLBE_FBO_Sources(pingtex[0][i-1], r_nulltex);
			qglViewport (0, 0, texwidth[i], texheight[i]);
			R2D_ScalePic(0, vid.height, vid.width, -(int)vid.height, bloomrescale);
			if (R2D_Flush)
				R2D_Flush();
			intex = pingtex[0][i];
			r_worldentity.glowmod[0] = 1.0 / intex->width;
		}
		else
			r_worldentity.glowmod[0] = (sourcepass ? 1.0 : 2.0) / intex->width;

		r_worldentity.glowmod[1] = 0;
		GLBE_FBO_Update(&fbo_bloom, 0, &pingtex[1][i], 1, r_nulltex, 0, 0, 0);
		GLBE_FBO_Sources(intex, r_nulltex);
		qglViewport (0, 0, pingtex[1][i]->width, pingtex[1][i]->height);
		BE_SelectEntity(&r_worldentity);
		R2D_ScalePic(0, vid.height, vid.width, -(int)vid.height, bloomblur);
		if (R2D_Flush)
			R2D_Flush();

		r_worldentity.glowmod[0] = 0;
		r_worldentity.glowmod[1] = 1.0 / (sourcepass ? texwidth[i] : texheight[i]);
		if (sourcepass)
			r_worldentity.glowmod[2] = R_SourceBloomGain();
		GLBE_FBO_Update(&fbo_bloom, 0, &pingtex[0][i], 1, r_nulltex, 0, 0, 0);
		GLBE_FBO_Sources(pingtex[1][i], r_nulltex);
		qglViewport (0, 0, pingtex[0][i]->width, pingtex[0][i]->height);
		BE_SelectEntity(&r_worldentity);
		R2D_ScalePic(0, vid.height, vid.width, -(int)vid.height, bloomblur);

		intex = pingtex[0][i];
	}

	if (R2D_Flush)
		R2D_Flush();

	VectorCopy(saved, r_worldentity.glowmod);
	BE_SelectEntity(&r_worldentity);

	bloomfinal->defaulttextures->base			= intex;
	bloomfinal->defaulttextures->loweroverlay	= (i >= 2)?pingtex[0][i-2]:0;
	bloomfinal->defaulttextures->upperoverlay	= (i >= 3)?pingtex[0][i-3]:0;

	/*combine them onto the screen*/
	GLBE_FBO_Pop(oldfbo);
	GLBE_FBO_Sources(source, r_nulltex);
	GL_Set2D(false);
	return bloomfinal;
}
void R_BloomShutdown(void)
{
	GLBE_FBO_Destroy(&fbo_bloom);

	R_InitBloomTextures();
}
#endif

#endif
