/* fs_lzma.c -- raw-LZMA1 decode wrapper (zip compression method 14, as used by
   Source/Strata packed BSP pakfiles, and 7-zip).  Kept as its own translation unit
   so the public-domain LZMA SDK's type universe (Byte/UInt32/SizeT/Bool/True/False,
   from 7zTypes.h) never leaks into the main filesystem sources.  The only symbol
   exported is FS_LZMA_DecodeRaw(); fs_zip.c calls it with plain C types. */

#include <stdlib.h>
#include "LzmaDec.h"

static void *FS_LzmaAlloc(ISzAllocPtr p, size_t size) { (void)p; return malloc(size); }
static void  FS_LzmaFree (ISzAllocPtr p, void *a)     { (void)p; free(a); }
static const ISzAlloc fs_lzma_alloc = { FS_LzmaAlloc, FS_LzmaFree };

/* Decode a raw LZMA1 stream that expands to exactly dstlen bytes.  props points at
   the LZMA property bytes (propslen of them, normally 5).  The uncompressed size is
   known from the zip central directory, so we use LZMA_FINISH_ANY and simply stop
   once dstlen bytes have been produced (the stream may or may not carry an EOS mark).
   Returns 1 on success (exactly dstlen bytes produced), 0 on any failure.
   All buffers are caller-owned. */
int FS_LZMA_DecodeRaw(unsigned char *dst, size_t dstlen,
                      const unsigned char *src, size_t srclen,
                      const unsigned char *props, unsigned propslen)
{
	SizeT destLen = dstlen;
	SizeT srcLen  = srclen;
	ELzmaStatus status;
	SRes res;

	if (!dst || !src || !props || dstlen == 0 || propslen < LZMA_PROPS_SIZE)
		return 0;

	res = LzmaDecode(dst, &destLen, src, &srcLen, props, propslen,
	                 LZMA_FINISH_ANY, &status, &fs_lzma_alloc);

	return (res == SZ_OK && destLen == dstlen);
}

/* FTESurf Patch 2222: the same raw LZMA1 stream, decoded only as far as the reader has asked for.  dst (dstlen bytes,
   the whole decoded entry) is the dictionary, as in LzmaDecode, so a stopped decode resumes where it left off.  The hl2
   plugin opens each packed texture to read a 24-byte header (ITexture::IsTranslucent, the top mip's size): decoding the
   whole entry for that was most of a newer Source map's load (surf_nightingale: ~2.8 s of 4.3 s of LZMA).
   FS_LZMA_StreamTo returns how many bytes of dst are decoded; it stops early, for good, on a bad or short stream. */
typedef struct
{
	CLzmaDec dec;
	const unsigned char *src;
	size_t srclen, srcpos;
	int failed;
} fs_lzma_stream_t;

void *FS_LZMA_StreamBegin(unsigned char *dst, size_t dstlen, const unsigned char *src, size_t srclen,
                          const unsigned char *props, unsigned propslen)
{
	fs_lzma_stream_t *s;
	if (!dst || !src || !props || dstlen == 0 || propslen < LZMA_PROPS_SIZE)
		return NULL;
	s = malloc(sizeof(*s));
	if (!s)
		return NULL;
	LzmaDec_Construct(&s->dec);
	if (LzmaDec_AllocateProbs(&s->dec, props, propslen, &fs_lzma_alloc) != SZ_OK)
	{
		free(s);
		return NULL;
	}
	s->dec.dic = dst;
	s->dec.dicBufSize = dstlen;
	LzmaDec_Init(&s->dec);
	s->src = src;
	s->srclen = srclen;
	s->srcpos = 0;
	s->failed = 0;
	return s;
}

size_t FS_LZMA_StreamTo(void *stream, size_t want)
{
	fs_lzma_stream_t *s = stream;
	SizeT inlen, before;
	ELzmaStatus status;
	SRes res;
	if (want > s->dec.dicBufSize)
		want = s->dec.dicBufSize;
	while (!s->failed && s->dec.dicPos < want)
	{
		before = s->dec.dicPos;
		inlen = s->srclen - s->srcpos;
		res = LzmaDec_DecodeToDic(&s->dec, want, s->src + s->srcpos, &inlen, LZMA_FINISH_ANY, &status);
		s->srcpos += inlen;
		if (res != SZ_OK || (!inlen && s->dec.dicPos == before))
			s->failed = 1;	//corrupt, or the input ran out first
	}
	return s->dec.dicPos;
}

void FS_LZMA_StreamEnd(void *stream)
{
	fs_lzma_stream_t *s = stream;
	if (!s)
		return;
	s->dec.dic = NULL;	//caller-owned
	LzmaDec_FreeProbs(&s->dec, &fs_lzma_alloc);
	free(s);
}
