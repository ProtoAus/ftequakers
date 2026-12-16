#include "../plugin.h"
#ifdef HAVE_ZSTD
//FTESurf Patch 292: VTF 7.6 auxiliary compression (Strata) is Zstandard.  Linked statically from
//msys2's ucrt64 libzstd.a by plugins/Makefile on win64; see Image_ReadVTFFile.
#include <zstd.h>
#endif

static plugimagefuncs_t *imagefuncs;
extern cvar_t *hl2_texdiag;	//FTESurf Patch 239, registered in mod_vbsp.c as "r_texdiag"

//many of these look like dupes, not really sure how they're meant to work. probably legacy.
typedef enum {
	VMF_INVALID=-1,
	VMF_RGBA8=0,
	VMF_ABGR8=1,	//FTESurf Patch 239: 421 instances across 73 maps.  No PTI_ABGR8 exists; byte-reversed in place, below.
	VMF_RGB8=2,
	VMF_BGR8=3,
//	VMF_RGB565=4,	//zero instances in the library; BGR565 (17) is the one that shows up (Patch 783)
	VMF_I8=5,
	VMF_IA8=6,
//	VMF_P8=7,
//	VMF_A8=8,
//	VMF_RGB8_BS=9,
//	VMF_BGR8_BS=10,
//	VMF_ARGB_BS=11,
	VMF_BGRA8=12,
	VMF_BC1=13,
	VMF_BC2=14,
	VMF_BC3=15,
	VMF_BGRX8=16,
	VMF_BGR565=17,	//FTESurf Patch 783: 6 files, 3 maps
//	VMF_BGRX5551=18,
	VMF_BGRA4444=19,	//FTESurf Patch 783: 5 files, 3 maps -- surf_boreas's end-room smoke
	VMF_BC1A=20,
	VMF_BGRA5551=21,	//FTESurf Patch 783: none in the library; the same mapping as the other two
	VMF_UV88=22,
//	VMF_UVWQ8=23,
	VMF_RGBA16F=24,
	VMF_RGBA16N=25,	//FTESurf Patch 239: an exact PTI_RGBA16 match, so it costs nothing to accept
//	VMF_UVLX8=26,
	VMF_MAX,
	/*
	FTESurf Patch 239: Strata Source -- the VTF 7.6 branch Momentum Mod ships --
	appends its own block formats high, clear of the console ids the other
	branches took.  Neither is in any published IMAGE_FORMAT enum, so they were
	identified from the shipped files themselves: both are 16 bytes per 4x4
	block (exact file-size arithmetic on a 1024x1024/11-mip sample and a
	32x32/6-mip/6-face one), 70's blocks are 99.7% BC7 mode 6 with zero invalid
	blocks -- a textbook BC7 encoder signature -- and 71 appears only on
	`.hdr.vtf` env cubemaps, which is BC6H's whole purpose.  375 instances
	across 40 maps between them.
	*/
	VMF_BC7=70,
	VMF_BC6H=71
} fmtfmt_t;
static uploadfmt_t ImageVTF_VtfToFTE(fmtfmt_t f, unsigned int vtfflags)
{
	switch(f)
	{
	case VMF_BC1:
		/*
		FTESurf Patch 239: TEXTUREFLAGS_ONEBITALPHA.

		DXT1 always decodes a c0<=c1 block's index-3 texels as transparent, so
		vtex records the intent in the header FLAGS and keeps writing plain
		DXT1 -- which is why IMAGE_FORMAT_DXT1_ONEBITALPHA (20), the case
		handled just below, appears ZERO times in the whole library while the
		flag appears on ordinary DXT1.  Reading the format alone therefore
		never saw a cutout.

		Honest scope: 2 instances, one unique file (materials/plar/mipmap.vtf,
		in bhop_/surf_tripportals), and that file's 1367 blocks contain no
		texel that decodes transparent -- so this changes no pixel that exists
		today.  It is here because the next map to ship one should not have to
		rediscover why its cutout is opaque.
		*/
		return (vtfflags & 0x1000)?PTI_BC1_RGBA:PTI_BC1_RGB;
	case VMF_BC1A:
		return PTI_BC1_RGBA;
	case VMF_BC2:
		return PTI_BC2_RGBA;
	case VMF_BC3:
		return PTI_BC3_RGBA;
	case VMF_RGB8:
		return PTI_RGB8;
	case VMF_RGBA8:
		return PTI_RGBA8;
	case VMF_BGR8:
		return PTI_BGR8;
	case VMF_BGRA8:
		return PTI_BGRA8;
	case VMF_BGRX8:
		return PTI_BGRX8;
	case VMF_RGBA16F:
		return PTI_RGBA16F;
	case VMF_RGBA16N:
		return PTI_RGBA16;
	case VMF_ABGR8:
		return PTI_RGBA8;	//byte order corrected in place after the mips are laid out, see below
	case VMF_BC7:
		return PTI_BC7_RGBA;
	case VMF_BC6H:
		return PTI_BC6_RGB_UFLOAT;
	case VMF_UV88:
		return PTI_RG8;
	case VMF_I8:
		return PTI_L8;
	case VMF_IA8:
		return PTI_L8A8;
	/*
	FTESurf Patch 783: Source's 16-bit formats are bitfields with the FIRST-named channel
	in the low bits (public/bitmap/imageformat.h:230-284, BGRA4444_t: b bits 0-3 .. a
	bits 12-15).  These PTIs only size the mip chain at 2 bytes a texel; the texels are
	expanded to BGRA8/BGRX8 after the layout -- see the Patch 783 block there.
	*/
	case VMF_BGRA4444:
		return PTI_ARGB4444;
	case VMF_BGRA5551:
		return PTI_ARGB1555;
	case VMF_BGR565:
		return PTI_RGB565;
	case VMF_INVALID:
		return PTI_INVALID;

	default:
		return PTI_INVALID;
	}
}

//FTESurf Patch 887: half float in, half float out, every bit pattern once (VTF_Init).
static unsigned short vtf_lin2srgb[65536], vtf_quarter[65536];
static cvar_t *vtf_vid_srgb, *hl2_envmap_hdrfallback;
static float VTF_HalfToFloat(unsigned int h)
{
	unsigned int e = (h >> 10) & 31, m = h & 1023;
	float f;
	if (e == 31)
		f = m ? 0 : 65504;	//NaN -> 0, inf -> the largest finite half
	else if (!e)
		f = ldexpf((float)m, -24);
	else
		f = ldexpf((float)(m | 1024), (int)e - 25);
	return (h & 0x8000) ? -f : f;
}
static float VTF_SRGBEncode(float c)
{
	if (!(c > 0))
		return 0;	//negative or NaN
	if (c <= 0.0031308f)
		return c * 12.92f;
	return 1.055f * powf(c, 1/2.4f) - 0.055f;	//keeps rising past 1: an HDR texel stays brighter
}
static unsigned short VTF_FloatToHalf(float f)	//f >= 0
{
	int e;
	unsigned int frac, x;
	float m;
	if (!(f > 0))
		return 0;
	if (f >= 65504)
		return 0x7bff;
	m = frexpf(f, &e);	//f = m * 2^e, m in [0.5, 1)
	if (e < -13)
		return (unsigned short)(f * 16777216.0f + 0.5f);	//subnormal: f / 2^-24
	x = (unsigned int)(e - 1 + 15);
	frac = (unsigned int)((2*m - 1) * 1024 + 0.5f);
	if (frac == 1024)
	{
		frac = 0;
		x++;
	}
	if (x >= 31)
		return 0x7bff;
	return (unsigned short)((x << 10) | frac);
}

struct pendingtextureinfo *Image_ReadVTFFile(unsigned int flags, const char *fname, qbyte *filedata, size_t filesize)
{
	struct vtf_s
	{
		char magic[4];
		unsigned int major,minor;
		unsigned int headersize;

		unsigned short width, height;
		unsigned int flags;
		unsigned short numframes, firstframe;
		unsigned int pad1;

		vec3_t reflectivity;
		float pad2;

		float bumpmapscale;
		unsigned int imgformat;
		unsigned char mipmapcount;
		unsigned char lowresfmt_misaligned[4];
		unsigned char lowreswidth;
		unsigned char lowresheight;

		//7.2
		unsigned char depth_misaligned[2];
		//7.3
		unsigned char pad3[3];
		unsigned int numresources;
		/*
		FTESurf Patch 239: the resource table starts at 80, not at 72.

		Valve's VTFFileHeader_t ends `unsigned int numResources;` followed by
		`unsigned char pad5[8];`, and this struct omitted the padding -- so
		`filedata+sizeof(*vtf)` addressed the table eight bytes, i.e. exactly
		one entry, early.  Every restable[i] then read entry i-1, and the loop
		(i < numresources) fell one short of the last real entry.

		Measured, not assumed: across 3807 v7.3+ VTFs packed in the map
		library, headerSize == 80 + numresources*8 in 3807 of 3807 cases,
		bytes 72..79 are zero in all of them, and the first real resource tag
		(0x30 high-res, or 0x01 low-res) sits at 80.

		It has been harmless by luck.  The files where the walk missed the last
		entry all fell through to the headerSize path below, which computed a
		byte-identical offset every time.  That luck ends at the first 7.6 file
		whose image resource is last in the table -- Strata's auxiliary
		compression puts other resources ahead of it.
		*/
		unsigned char pad4[8];
	} *vtf;
	fmtfmt_t vmffmt, lrfmt;
	unsigned int bw, bh, bd, bb;
	qbyte *end = filedata + filesize;
	unsigned int faces, storedfaces, frame, frames, miplevel, miplevels, img;
	unsigned int w, h, d = 1;
	size_t	datasize;
	unsigned int version;

	struct pendingtextureinfo *mips;

	vtf = (void*)filedata;

	if (memcmp(vtf->magic, "VTF\0", 4))
		return NULL;

	// erysdren: do endian swapping
	vtf->major = LittleLong(vtf->major);
	vtf->minor = LittleLong(vtf->minor);
	vtf->headersize = LittleLong(vtf->headersize);
	vtf->width = LittleShort(vtf->width);
	vtf->height = LittleShort(vtf->height);
	vtf->flags = LittleLong(vtf->flags);
	vtf->numframes = LittleShort(vtf->numframes);
	vtf->firstframe = LittleShort(vtf->firstframe);
	vtf->pad1 = LittleLong(vtf->pad1);
	vtf->reflectivity[0] = LittleFloat(vtf->reflectivity[0]);
	vtf->reflectivity[1] = LittleFloat(vtf->reflectivity[1]);
	vtf->reflectivity[2] = LittleFloat(vtf->reflectivity[2]);
	vtf->pad2 = LittleFloat(vtf->pad2);
	vtf->bumpmapscale = LittleFloat(vtf->bumpmapscale);

	version = (vtf->major<<16)|vtf->minor;
	//7.6 (Strata Source) is 7.5 + optional extra resource types; the fields we read and the resource
	//table (parsed for 7.3+ below) are unchanged, so accept it. NOTE: 7.6 also allows per-image
	//"auxiliary compression" (an 'AXC' resource); maps that use it would need that decoded here too, but
	//the packed 7.6 textures seen so far carry an uncompressed high-res image resource like 7.5.
	if (version > 0x00070006)
	{
		Con_Printf("%s: VTF version %i.%i is not supported\n", fname, vtf->major, vtf->minor);
		return NULL;
	}

	//FTESurf Patch 239: byte 1 was shifted 16, colliding with byte 2, so any
	//low-res format above 255 decoded wrong.  The bytes are also assembled
	//little-end-first right here, which means the result is ALREADY in host
	//order -- the LittleLong() that wrapped it would have swapped it a second
	//time on a big-endian host.  (Exposure today is nil: every lowResImageFormat
	//in the library is 5, 12, 13, 14, 15 or -1, and the -1 files all have
	//lowreswidth/height 0, which the guard below skips.)
	lrfmt = (fmtfmt_t)(int)((vtf->lowresfmt_misaligned[0]<<0)|(vtf->lowresfmt_misaligned[1]<<8)|(vtf->lowresfmt_misaligned[2]<<16)|((unsigned int)vtf->lowresfmt_misaligned[3]<<24));
	vmffmt = LittleLong(vtf->imgformat);

	/*
	FTESurf Patch 239: FAIL HERE, LOUDLY, RATHER THAN RETURN A TEXTURE MADE OF
	NOTHING.

	An IMAGE_FORMAT this loader does not map returns PTI_INVALID, and
	PTI_INVALID's block size is zero bytes -- Image_BlockSizeForEncoding starts
	its byte count at 0 and the TF_INVALID arm never writes it.  Every mip level
	then computes datasize 0, `filedata` never advances, and the function
	returns a NON-NULL texture containing no data at all.  Downstream,
	GL_LoadTextureMips finds a null format entry, the texture is quietly marked
	TEX_FAILED, and not one line is printed by anybody.  The surface draws as
	the missing-texture placeholder and the log says nothing whatsoever, which
	is the worst possible shape for a bug -- it looks exactly like a texture the
	map forgot to pack.

	This is not theoretical and it is not rare: 808 VTF instances across 112 of
	the 1310 maps (8.5%) take this path today.  The bulk of them are the three
	formats Patch 239 now decodes -- ABGR8888 (421), Strata BC6H (193) and
	Strata BC7 (182+19) -- and after those the residue is 21 files in formats
	FTE genuinely has no pixel layout for (BGR565, BGRA4444, A8, the two
	_BLUESCREEN colour-key formats, UVWQ8888, UVLX8888).  Those 21 now say so by
	name instead of vanishing.  (Patch 783 decodes BGR565 and BGRA4444 after all, by
	expanding them to 8 bits a channel.)

	Placed before anything is allocated and before `filedata` has moved, so
	returning NULL leaves the caller's BZ_Free(filedata) correct.
	*/
	if (ImageVTF_VtfToFTE(vmffmt, vtf->flags) == PTI_INVALID)
	{
		Con_Printf(CON_ERROR"%s: unsupported VTF image format %i\n", fname, (int)vmffmt);
		return NULL;
	}

	//And the other half of "it was undiagnosable": say what every file actually
	//is, under the same r_texdiag the rest of the plugin reports through.  The
	//formats this patch added are the interesting ones -- 1 (ABGR8888), 70 (BC7)
	//and 71 (BC6H) used to end here as a silent 0-byte texture.
	if (hl2_texdiag && hl2_texdiag->ival)
		Con_Printf("[texdiag] VTF %-46s v%i.%i fmt=%i flags=0x%x -> pti=%i %ix%i\n",
			fname, (int)vtf->major, (int)vtf->minor, (int)vmffmt, (unsigned)vtf->flags,
			(int)ImageVTF_VtfToFTE(vmffmt, vtf->flags), (int)vtf->width, (int)vtf->height);

	mips = NULL;
#define VTF_RES_AXC 0x00435841	//FTESurf Patch 292: 'A','X','C' -- Strata's auxiliary compression
	size_t axcofs = 0;			//FTESurf Patch 292: where that resource's data is, 0 = none
	qbyte *axcraw = NULL;		//FTESurf Patch 292: the inflated chain, when there was one
	if (version >= 0x00070003)
	{
		int i;
		size_t imgofs = 0;
		qboolean haveimg = false;
		struct
		{
			unsigned int rtype;
			unsigned int rdata; //usually an offset.
		} *restable = (void*)(filedata+sizeof(*vtf));
		/*
		FTESurf Patch 292: walk the WHOLE table.  This loop used to stop at the
		high-res image, which was only safe while nothing else in the table could
		change how that image is read.  Strata's 'AXC' resource does -- it says the
		image is compressed -- and it can sit on either side of the image entry.
		*/
		for (i = 0; i < LittleLong(vtf->numresources); i++, restable++)
		{
			unsigned int rtype = LittleLong(restable->rtype) & 0x00ffffff;
			if (rtype == 0x30 && !haveimg)
			{
				imgofs = LittleLong(restable->rdata);
				haveimg = true;
			}
			else if (rtype == VTF_RES_AXC)
				axcofs = LittleLong(restable->rdata);
			//other unknown resource types.
		}
		if (haveimg)
		{
			mips = plugfuncs->Malloc(sizeof(*mips));
			mips->extrafree = filedata;
			filedata += imgofs;
		}
	}
	if (!mips)
	{
		mips = plugfuncs->Malloc(sizeof(*mips));
		mips->extrafree = filedata;

		//skip the header
		filedata += vtf->headersize;
		//and skip the low-res image too.
		if (vtf->lowreswidth && vtf->lowresheight)
			imagefuncs->BlockSizeForEncoding(ImageVTF_VtfToFTE(lrfmt, 0), &bb, &bw, &bh, &bd);	//0: the header flags describe the high-res image; a thumbnail is never a cutout
		else
			bb=bw=bh=bd=1;
		datasize = ((vtf->lowreswidth+bw-1)/bw) * ((vtf->lowresheight+bh-1)/bh) * ((1/*vtf->lowresdepth*/+bd-1)/bd) * bb;
		filedata += datasize;
	}

	//now handle the high-res image
	if (mips)
	{
		mips->type = (vtf->flags & 0x4000)?PTI_CUBE:PTI_2D;

		/*
		FTESurf Patch 195: a multi-frame VTF, when something asks for one.

		`frames = 1;//vtf->numframes;` truncated every flipbook in the game to
		frame 0 -- 3,342 materials across 741 maps drive one with an
		AnimatedTexture proxy, including surf_demise's smoke, which Patch 189
		gave a scroll and which still could not cycle.

		The parsing was already all here: the loop below walks
		`frame < vtf->numframes` and the file stores every frame of a mip level
		CONTIGUOUSLY, which is exactly the layout PTI_2D_ARRAY wants -- one mip
		per level, `depth` layers deep.  So this is a layout reinterpretation,
		not new decoding.

		OPT-IN, on the requested texture type.  A VTF is loaded by name and the
		loader cannot know what the shader will do with it, so returning an array
		for every multi-frame file would hand a sampler2DArray to every existing
		sampler2D and break materials that render correctly today.  The caller
		asks with IF_TEXTYPE_2D_ARRAY -- which the shader script already spells
		`map "$2darray:name"` (gl_shader.c:1022) -- and anything that does not ask
		keeps frame 0 and the behaviour that shipped.
		*/
		if ((flags & IF_TEXTYPEMASK) == IF_TEXTYPE_2D_ARRAY && mips->type == PTI_2D && vtf->numframes > 1)
			mips->type = PTI_2D_ARRAY;

		mips->encoding = ImageVTF_VtfToFTE(vmffmt, vtf->flags);	//flags is host order already, swapped at the top
		imagefuncs->BlockSizeForEncoding(mips->encoding, &bb, &bw, &bh, &bd);

		miplevels = vtf->mipmapcount;
		// P1559: NOMIP keeps the top level (surf_null's grate vanished with lower mips).
		// Only the engine's point-minification policy may opt a texture back into its stored chain.
		if ((vtf->flags & 0x100) && !(flags & IF_POINTMIP) && miplevels > 1)
			miplevels = 1;
		frames = (mips->type==PTI_2D_ARRAY)?vtf->numframes:1;
		faces = ((mips->type==PTI_CUBE)?6:1);

		/*
		FTESurf Build 13: VTF cubemaps before 7.5 store SEVEN faces, not six.

		Valve's CVTFTexture::FaceCount() returns CUBEMAP_FACE_COUNT (7) for an
		envmap when the minor version is below 5, and 6 at 7.5 and above -- the
		seventh is a precomputed spheremap that was dropped in 7.5.  It is
		stored per mip level, interleaved with the real faces, so it is part of
		the STRIDE whether or not anything wants it.

		This matters the moment env_cubemap works at all: surf_666's and
		surf_pipeline's baked cubemaps are v7.4, so with a stride of 6 every
		mip after the first reads from the wrong offset and the cube decodes to
		noise.  surf_utopia's are v7.6 and would have been fine, which is
		exactly the kind of split that looks like "cubemaps work on some maps".

		So: seven for the stride, six for what we upload.
		*/
		//Patch 990: a pre-7.5 cube saved without the spheremap has 6. firstframe 0xffff says so
		//(VTFLib's GetFaceCount), and so does a chain that fills exactly 6 faces and not 7.
		//Library census: 51 marked files fit 6, 30 unmarked fit 6, 40,701 fit 7, none marked fit 7.
		storedfaces = faces;
		if (mips->type==PTI_CUBE && vtf->major == 7 && vtf->minor < 5 && vtf->firstframe != 0xffff)
		{
			size_t chain = 0;
			for (miplevel = 0; miplevel < vtf->mipmapcount; miplevel++)
			{
				w = vtf->width>>miplevel;	if (!w) w = 1;
				h = vtf->height>>miplevel;	if (!h) h = 1;
				chain += (size_t)((w+bw-1)/bw) * ((h+bh-1)/bh) * ((d+bd-1)/bd) * bb * vtf->numframes;
			}
			storedfaces = 7;
			if (filedata <= end && chain && (size_t)(end - filedata) == chain*6)
				storedfaces = 6;
		}

		/*
		Patch 195: an array is one mip PER LEVEL, `frames` layers deep -- not one
		mip per (level, frame) pair.  So the decay loop below only has miplevels
		to give, and it must never drop layers: mip[].datasize says how many are
		there, and shortening the count while leaving the size would read past
		the file.  In practice it never fires for an array -- a VTF has at most
		~14 mip levels against countof(mips->mip).
		*/
		if (mips->type == PTI_2D_ARRAY)
			mips->mipcount = miplevels;
		else
			mips->mipcount = miplevels * frames;
		while (mips->mipcount > countof(mips->mip))
		{
			if (miplevels > 1)
				miplevels--;
			else if (mips->type != PTI_2D_ARRAY && frames > 1)
				frames--;
			else
				break;
			mips->mipcount = (mips->type == PTI_2D_ARRAY) ? miplevels : miplevels * frames;
		}
		if (!mips->mipcount || mips->mipcount > countof(mips->mip))
		{
			plugfuncs->Free(mips);
			return NULL;
		}
		/*
		FTESurf Patch 292: Strata's auxiliary compression -- VTF 7.6's 'AXC' resource.

		surf_fantasy's pine trees drew as solid black silhouettes, and the textures were
		the cause, not the lighting.  Momentum's own mount/hl2_dir.vpk re-packs HL2 and
		both episodes as VTF 7.6 with every mip level Zstandard-compressed:
		models/props_foliage/arbre01.vtf is 2,140,743 bytes there against 5,592,664 for
		the same 2048x2048 DXT5 chain in ep2.  This loader read the zstd frames straight
		off as DXT5 blocks, because the 7.6 note at the version check assumed "the packed
		7.6 textures seen so far carry an uncompressed high-res image resource".  They
		did; the mount's do not.

		The resource, measured on arbre01 (12 levels) and ferns01 (10):
		    uint32  length of what follows       (4 + 4*mipmapcount)
		    uint16  compression level            (22)
		    uint16  method                       (93 = Zstandard)
		    uint32  compressed size of each mip level, SMALLEST level first -- the
		            file's own order, so entry k is level mipmapcount-1-k
		and the image resource is those frames laid end to end: arbre01's twelve sizes
		sum to its file length less the image offset, exactly.  In a single-frame file one
		frame holds a whole level (Patch 875 below has the rest), so the chain is inflated once into a
		buffer laid out exactly as an uncompressed file's would be, and the loop below
		walks it unchanged.

		Only with HAVE_ZSTD.  Without it a compressed file fails LOUDLY here and draws
		as the missing-texture placeholder with a console line, not as garbage.
		*/
		if (axcofs)
		{
#define AXC_LE32(p) ((unsigned int)(p)[0] | ((unsigned int)(p)[1]<<8) | ((unsigned int)(p)[2]<<16) | ((unsigned int)(p)[3]<<24))
			const qbyte *axc = (const qbyte*)mips->extrafree + axcofs;
			unsigned int nlevels = vtf->mipmapcount;
			unsigned int axclen = 0, method;
			if (axc + 8 > end || (axclen = AXC_LE32(axc)) < 4 + 4*nlevels || axc + 4 + axclen > end)
			{
				Con_Printf(CON_ERROR"%s: VTF 7.6 auxiliary-compression resource is truncated\n", fname);
				plugfuncs->Free(mips);
				return NULL;
			}
			method = axc[6] | ((unsigned int)axc[7]<<8);
#ifndef HAVE_ZSTD
			Con_Printf(CON_ERROR"%s: VTF 7.6 auxiliary compression (method %u) needs a build with zstd\n", fname, method);
			plugfuncs->Free(mips);
			return NULL;
#else
			if (method != 93)
			{
				Con_Printf(CON_ERROR"%s: VTF 7.6 auxiliary compression method %u is not implemented (93, Zstandard, is)\n", fname, method);
				plugfuncs->Free(mips);
				return NULL;
			}
			else
			{
				/*
				FTESurf Patch 875: a multi-frame or cube 7.6 file carries one zstd frame per
				level x frame (x face), not one per level: Momentum's dev/water_normal (9
				levels, 29 frames) has 261, its 8 cubemaps 6 per level.  Census of the mount's
				5,589 AXC files: per level 5,521, per level x frame 60, per level x face 8, no
				other shape.  Entries stay smallest level first, then frame, then face -- the
				uncompressed layout -- so each inflates to its level's size / entries a level.
				*/
				size_t total = 0, srcofs = 0, outofs = 0, comp = 0;
				unsigned int k, j, n = (axclen - 4) / 4, per = n / nlevels;
				if (n % nlevels || !per || (storedfaces * vtf->numframes) % per || filedata > end)
				{
					Con_Printf(CON_ERROR"%s: VTF 7.6 auxiliary compression has %u entries for %u levels\n", fname, n, nlevels);
					plugfuncs->Free(mips);
					return NULL;
				}
				/*
				Validate before allocating (the allocator Sys_Errors on failure, so a few-KB
				hostile file in a map pak must not reach it): every entry lies in the file and
				its zstd frame declares the size this level expects (all 22,266 of the mount's
				frames declare one), the total is at most 32768x the compressed bytes (zstd's
				ceiling, a 4-byte RLE block per 128 KiB: a solid 2048^2 DXT1 chain is ~10,000x) and
				at most 256 MB (its largest is 10 MB; an uncompressed 4096^2 RGBA16F chain
				fits).
				*/
				for (k = 0; k < nlevels; k++)
				{
					unsigned int lvl = nlevels-1-k;
					size_t want;
					unsigned long long decl;
					w = vtf->width>>lvl;	if (!w) w = 1;
					h = vtf->height>>lvl;	if (!h) h = 1;
					want = (size_t)((w+bw-1)/bw) * ((h+bh-1)/bh) * ((d+bd-1)/bd) * bb * storedfaces * vtf->numframes;
					total += want;
					want /= per;
					for (j = 0; j < per; j++)
					{
						size_t csize = AXC_LE32(axc + 8 + 4*(k*per + j));
						if (csize > (size_t)(end - filedata) - comp)
							break;
						decl = ZSTD_getFrameContentSize(filedata + comp, csize);
						if (decl == ZSTD_CONTENTSIZE_ERROR || (decl != ZSTD_CONTENTSIZE_UNKNOWN && decl != want))
							break;
						comp += csize;
					}
					if (j < per)
						break;
				}
				if (k < nlevels || total > (size_t)256*1024*1024 || total / 32768 > comp)
				{
					Con_Printf(CON_ERROR"%s: VTF 7.6 auxiliary-compressed image does not match its header\n", fname);
					plugfuncs->Free(mips);
					return NULL;
				}
				axcraw = plugfuncs->Malloc(total);
				for (k = 0; k < nlevels; k++)
				{
					unsigned int lvl = nlevels-1-k;	//the file's order: smallest level first
					size_t want, got, csize = 0;
					w = vtf->width>>lvl;	if (!w) w = 1;
					h = vtf->height>>lvl;	if (!h) h = 1;
					want = (size_t)((w+bw-1)/bw) * ((h+bh-1)/bh) * ((d+bd-1)/bd) * bb * storedfaces * vtf->numframes / per;
					for (j = 0; j < per; j++)
					{
						csize = AXC_LE32(axc + 8 + 4*(k*per + j));
						if (filedata + srcofs + csize > end)
							break;
						got = ZSTD_decompress(axcraw + outofs, want, filedata + srcofs, csize);
						if (ZSTD_isError(got) || got != want)
							break;
						srcofs += csize;
						outofs += want;
					}
					if (j < per)
						break;
				}
				if (k < nlevels)
				{
					Con_Printf(CON_ERROR"%s: VTF 7.6 auxiliary-compressed mip level %u would not inflate\n", fname, nlevels-1-k);
					plugfuncs->Free(axcraw);
					plugfuncs->Free(mips);
					return NULL;
				}
				filedata = axcraw;
				end = axcraw + total;
			}
#endif
#undef AXC_LE32
		}

		for (miplevel = vtf->mipmapcount; miplevel-- > 0;)
		{	//smallest to largest, which is awkward.
			qbyte *levelbase = filedata;	//Patch 195: frame 0 of THIS level
			w = vtf->width>>miplevel;
			h = vtf->height>>miplevel;
			if (!w)
				w = 1;
			if (!h)
				h = 1;
			datasize = ((w+bw-1)/bw) * ((h+bh-1)/bh) * ((d+bd-1)/bd) * bb;
			// Every stored frame contributes to the next mip's offset, even when
			// a sampler2D requests only frame zero. Never stop at output capacity.
			if (!vtf->numframes || filedata > end ||
				datasize > (size_t)(end-filedata) / storedfaces / vtf->numframes)
			{
				Con_Printf(CON_ERROR"%s: truncated VTF mip level %u\n", fname, miplevel);
				if (axcraw)
					plugfuncs->Free(axcraw);
				plugfuncs->Free(mips);
				return NULL;
			}
			for (frame = 0; frame < vtf->numframes; frame++)
			{
				if (frame < frames && miplevel < miplevels && mips->type != PTI_2D_ARRAY)
				{
					img = miplevel + frame*miplevels;
					mips->mip[img].width = w;
					mips->mip[img].height = h;
					mips->mip[img].depth = faces;
					mips->mip[img].data = filedata;
					mips->mip[img].datasize = datasize*faces;
				}
				filedata += datasize*storedfaces;
			}
			//Patch 195: every frame of this level in one layered mip.  faces and
			//storedfaces are both 1 here (a cube is never turned into an array
			//above), so the frames really are contiguous from levelbase.
			if (miplevel < miplevels && mips->type == PTI_2D_ARRAY)
			{
				if (levelbase + datasize*frames > end)
				{	//truncated file: keep what is whole, drop this level and the rest
					mips->mipcount = miplevels = miplevel;
					continue;
				}
				mips->mip[miplevel].width = w;
				mips->mip[miplevel].height = h;
				mips->mip[miplevel].depth = frames;
				mips->mip[miplevel].data = levelbase;
				mips->mip[miplevel].datasize = datasize*frames;
			}
		}
	}
	/*
	FTESurf Patch 239: IMAGE_FORMAT_ABGR8888 -> PTI_RGBA8, reversed in place.

	This is the single biggest format the loader used to reject -- 421 instances
	in 73 maps -- and FTE has no PTI_ABGR8 to name it with, so the four bytes of
	each texel are reversed where they lie.  That is safe here: the bytes are in
	the file buffer that mips->extrafree owns and will free, no two mip[] entries
	overlap, and every mip[] pointer has already been assigned above, so the
	walk covers exactly what will be uploaded and nothing else.

	mip.datasize is the authority on how much to touch, not width*height*depth:
	for a cubemap it is the six faces we upload rather than the seven a pre-7.5
	file stores, and for a 2D array it is every layer of the level.  Both are
	contiguous from mip.data.
	*/
	if (mips && vmffmt == VMF_ABGR8)
	{
		unsigned int m, p, n;
		for (m = 0; m < mips->mipcount; m++)
		{
			qbyte *px = mips->mip[m].data;
			if (!px)
				continue;
			n = (unsigned int)(mips->mip[m].datasize / 4);
			for (p = 0; p < n; p++, px += 4)
			{
				qbyte a=px[0], b=px[1], g=px[2], r=px[3];
				px[0]=r; px[1]=g; px[2]=b; px[3]=a;
			}
		}
	}

	//FTESurf Patch 887: a float cubemap (.hdr.vtf) is linear light, and Source writes its envmap
	//term through an sRGB encode; the shaders here add textureCube().rgb straight into a gamma
	//framebuffer, so surf_demise's red underlay drew at 12/255 for Source's ~69. Encode once here.
	//vid_srgb 1/2 (and -1) encode in the framebuffer instead, so they keep the linear texels.
	//FTESurf Patch 1758: a float HDR sky face (the sky loader's IF_HDRDECOMPRESS) is linear light
	//too and the sky draws it straight into the same framebuffer, so it is encoded the same way.
	if (mips && (mips->type == PTI_CUBE || (flags & IF_HDRDECOMPRESS)) && vmffmt == VMF_RGBA16F)
	{
		unsigned int m;
		size_t p, n;
		qboolean encode = !(vtf_vid_srgb && vtf_vid_srgb->ival);
		float scale = 1;
		// P2402: compensate only a black LDR probe replaced by its HDR bake. Apply in
		// linear light, before gamma encoding, for every face and mip on both backends.
		if (mips->type == PTI_CUBE && (flags & IF_LDRCUBEFALLBACK) && hl2_envmap_hdrfallback)
		{
			scale = bound(0, hl2_envmap_hdrfallback->value, 1);
			Con_DPrintf("%s: LDR cubemap fallback scale %g\n", fname, scale);
		}
		for (m = 0; (encode || scale != 1) && m < mips->mipcount; m++)
		{
			qbyte *px = mips->mip[m].data;
			if (!px)
				continue;
			n = mips->mip[m].datasize / 8;	//RGBA, two bytes a channel; alpha untouched
			for (p = 0; p < n; p++, px += 8)
			{
				unsigned int c;
				for (c = 0; c < 6; c += 2)
				{
					unsigned short h = px[c] | (px[c+1]<<8);
					if (scale == 0.25f)
						h = vtf_quarter[h];
					else if (scale != 1)
						h = VTF_FloatToHalf(VTF_HalfToFloat(h) * scale);
					if (encode)
						h = vtf_lin2srgb[h];
					px[c] = h & 0xff;
					px[c+1] = h >> 8;
				}
			}
		}
		if (encode)
			Con_DPrintf("%s: linear float %s encoded to sRGB (Patch 887/1758)\n", fname, (mips->type == PTI_CUBE) ? "cubemap" : "sky face");
	}

	/*
	FTESurf Patch 783: the 16-bit formats are expanded here to BGRA8/BGRX8 rather than
	uploaded as PTI_ARGB4444/ARGB1555/RGB565.  The engine's own handling of those is
	unsafe: Vulkan claims ARGB4444 and then Sys_Errors creating it (vk_init.c), the
	software converters read the low bits as red (image.c Image_Tr_ARGB4444to8888,
	..1555to8888) where every renderer table and Source read blue, and nothing converts
	RGB565 at all.  The layout above still sized the mips at 2 bytes a texel.
	*/
	if (mips && (vmffmt == VMF_BGRA4444 || vmffmt == VMF_BGRA5551 || vmffmt == VMF_BGR565))
	{
		unsigned int m, p, n;
		for (m = 0; m < mips->mipcount; m++)
		{
			const qbyte *src = mips->mip[m].data;
			qbyte *dst, *out;
			if (!src)
				continue;
			n = (unsigned int)(mips->mip[m].datasize / 2);
			out = dst = plugfuncs->Malloc(n * 4 + 1);
			for (p = 0; p < n; p++, src += 2, out += 4)
			{
				unsigned int v = src[0] | (src[1] << 8);
				if (vmffmt == VMF_BGRA4444)
				{
					out[0] = (v & 15) * 17;	out[1] = ((v >> 4) & 15) * 17;
					out[2] = ((v >> 8) & 15) * 17;	out[3] = (v >> 12) * 17;
				}
				else
				{
					unsigned int b = v & 31, r = (vmffmt == VMF_BGR565) ? (v >> 11) : ((v >> 10) & 31);
					unsigned int g = (vmffmt == VMF_BGR565) ? ((v >> 5) & 63) : ((v >> 5) & 31);
					out[0] = (b << 3) | (b >> 2);
					out[1] = (vmffmt == VMF_BGR565) ? ((g << 2) | (g >> 4)) : ((g << 3) | (g >> 2));
					out[2] = (r << 3) | (r >> 2);
					out[3] = (vmffmt == VMF_BGRA5551) ? ((v >> 15) ? 255 : 0) : 255;
				}
			}
			mips->mip[m].data = dst;
			mips->mip[m].datasize = n * 4;
			mips->mip[m].needfree = true;
		}
		mips->encoding = (vmffmt == VMF_BGR565) ? PTI_BGRX8 : PTI_BGRA8;
	}

	//nettest: Source compressed-HDR (RGBS) sky face — stored in a BGRA8 VTF, but the alpha
	// byte is a per-pixel LINEAR HDR scale (not real alpha). Flagged via the $hdr: shader name
	// prefix (IF_HDRDECOMPRESS). Uploading the raw bytes treated the scale as alpha -> banded/
	// dark. Decode to linear float (the engine repacks RGBA32F -> RGBA16F/byte on upload):
	//   linear.rgb = (rgb/255) * (alpha/255) * 8.0
	// as Valve's sky_hdr_compressed_rgbs shader (result.rgb = rgb*alpha; result *= InputScale=8).
	// $color tint is ignored (defaults to white).
	//FTESurf Patch 1758: the rgb bytes are LINEAR, not sRGB -- the shader samples them with sRGB
	// reads off (sky_hdr_dx9.cpp), and vtex chose each texel's scale so rgb*scale is the linear
	// colour.  The sRGB read this used to do bent every texel by its own scale step, which drew
	// contour bands through the clouds and turned bhop_canals' sky_day01_05_hdr a dark green; a
	// linear read of the same bytes is smooth and grey, as Momentum draws it.  Then, as Patch 887
	// does for float cubemaps, the linear result is encoded to sRGB for the gamma framebuffer
	// (vid_srgb 0); vid_srgb 1/2/-1 encode in the framebuffer and keep it linear.
	if (mips && (flags & IF_HDRDECOMPRESS) && vmffmt == VMF_BGRA8)
	{
		qboolean encode = !(vtf_vid_srgb && vtf_vid_srgb->ival);
		float *lut = plugfuncs->Malloc(256 * 256 * sizeof(float));	//[scale byte][rgb byte] -> the texel's channel
		unsigned int m, s, c;
		for (s = 0; s < 256; s++)
			for (c = 0; c < 256; c++)
			{
				float v = (float)(c * s) * (8.0f / (255.0f * 255.0f));	//alpha = linear HDR scale; *8 = InputScale
				lut[(s << 8) | c] = encode ? VTF_SRGBEncode(v) : v;
			}
		for (m = 0; m < mips->mipcount; m++)
		{
			const qbyte *src = mips->mip[m].data;
			unsigned int px = mips->mip[m].width * mips->mip[m].height * (unsigned int)mips->mip[m].depth;
			float *dst, *out;
			const float *row;
			unsigned int p;
			if (!src || !px)
				continue;
			out = dst = plugfuncs->Malloc(px * 4 * sizeof(float));
			for (p = 0; p < px; p++, src += 4, out += 4)
			{
				row = lut + (src[3] << 8);
				out[0] = row[src[2]];	//R  (VTF byte order is B,G,R,A)
				out[1] = row[src[1]];	//G
				out[2] = row[src[0]];	//B
				out[3] = 1.0f;
			}
			mips->mip[m].data = dst;
			mips->mip[m].datasize = px * 4 * (unsigned int)sizeof(float);
			mips->mip[m].needfree = true;
		}
		plugfuncs->Free(lut);
		mips->encoding = PTI_RGBA32F;
	}

	/*
	FTESurf Patch 292: the inflated chain becomes what the texture keeps.  Every mip[]
	pointer above was set into axcraw, so the file buffer holds nothing the upload needs
	any more -- only the header, which nothing past this point reads -- and it is freed
	here instead of being carried to the upload with its compressed payload.
	*/
	if (mips && axcraw)
	{
		qbyte *file = mips->extrafree;
		mips->extrafree = axcraw;
		plugfuncs->Free(file);
	}

	return mips;
}

static plugimageloaderfuncs_t vtffuncs =
{
	"Valve Texture File",
	sizeof(struct pendingtextureinfo),
	true,
	Image_ReadVTFFile,
};

qboolean VTF_Init(void)
{
	unsigned int h;

	imagefuncs = plugfuncs->GetEngineInterface(plugimagefuncs_name, sizeof(*imagefuncs));
	if (!imagefuncs)
		return false;
	//Patch 887: built here, before any loader thread can read it.
	for (h = 0; h < 65536; h++)
	{
		float linear = VTF_HalfToFloat(h);
		vtf_lin2srgb[h] = VTF_FloatToHalf(VTF_SRGBEncode(linear));
		// Keep the default off the per-texel float conversion path (22M channels on Olivia).
		vtf_quarter[h] = VTF_FloatToHalf(linear * 0.25f);
	}
	if (cvarfuncs)
	{
		vtf_vid_srgb = cvarfuncs->GetNVFDG("vid_srgb", "0", 0, NULL, NULL);
		hl2_envmap_hdrfallback = cvarfuncs->GetNVFDG("hl2_envmap_hdrfallback", "0.25", CVAR_ARCHIVE|CVAR_RENDERERLATCH,
			"Strength of HDR reflections substituted for black cubemaps on LDR-lit Source maps. 0 off, 1 original strength. Apply with vid_reload.", "Map Cvar Options");
	}
	return plugfuncs->ExportInterface(plugimageloaderfuncs_name, &vtffuncs, sizeof(vtffuncs));
}

