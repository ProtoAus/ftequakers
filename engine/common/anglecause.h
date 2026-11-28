#ifndef FTE_ANGLECAUSE_H
#define FTE_ANGLECAUSE_H
#include <string.h>
#include <stdio.h>

#define AC_MARKER_MAX 192
#define AC_WIRE_MAX 13

typedef struct {
	char nonce[33], op[21], basis[21], fmt[8], hex[AC_WIRE_MAX*2+1];
} anglecause_t;

static inline int AC_Decimal(const char *s)
{
	size_t n = strlen(s), i;
	if (!n || n > 20 || (n > 1 && *s == '0')) return 0;
	for (i = 0; i < n; i++) if (s[i] < '0' || s[i] > '9') return 0;
	return n < 20 || strcmp(s, "18446744073709551615") <= 0;
}
static inline int AC_U32(const char *s)
{
	return AC_Decimal(s) && (strlen(s) < 10 || (strlen(s) == 10 && strcmp(s, "4294967295") <= 0));
}
static inline int AC_Hex(const char *s, size_t n)
{
	size_t i;
	if (strlen(s) != n) return 0;
	for (i = 0; i < n; i++)
		if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return 0;
	return 1;
}
static inline int AC_Nibble(char c)
{
	return c <= '9' ? c-'0' : c-'a'+10;
}
static inline int AC_WireHex(const char *hex, int anglesize)
{
	int i, hi, lo;
	if (anglesize != 1 && anglesize != 2 && anglesize != 4) return 0;
	if (!AC_Hex(hex, 2*(1+3*anglesize))) return 0;
	if (anglesize == 4)
		for (i = 0; i < 3; i++)
		{
			hi = AC_Nibble(hex[8+i*8])*16 + AC_Nibble(hex[9+i*8]);
			lo = AC_Nibble(hex[6+i*8])*16 + AC_Nibble(hex[7+i*8]);
			if ((hi & 127) == 127 && (lo & 128)) return 0;
		}
	return 1;
}
static inline const char *AC_Format(int anglesize)
{
	return anglesize == 1 ? "qwabs1n" : anglesize == 2 ? "qwabs2n" : anglesize == 4 ? "qwabs4n" : "";
}
// P1865: svcfte_setangledelta is always three angle16 regardless of the stream's angle size.
#define AC_DELTA_FORMAT "qwdel2n"
static inline int AC_IsDelta(const char *fmt)
{
	return !strcmp(fmt, AC_DELTA_FORMAT);
}
// Outside this the (int) cast in MSG_WriteAngle16 is undefined; such a set goes out the old way with no row,
// and readers give a row claiming one no license (hidcheck ANGLE_DELTA_RANGE).
#define AC_DELTA_RANGE 1000000.0f
static inline int AC_DeltaInRange(const float target[3])
{
	int i;
	for (i = 0; i < 3; i++)
		if (!(target[i] >= -AC_DELTA_RANGE && target[i] <= AC_DELTA_RANGE)) return 0;
	return 1;
}
// The exact svcfte_setangledelta wire SV_SendFixAngle sends: per axis newa = target - SHORT2ANGLE(lastcmd)
// (float), then MSG_WriteAngle16's rounding, little-endian. Shared so the codec test covers the sent bytes.
static inline void AC_DeltaWire(unsigned char out[7], int service, const float target[3], const short lastcmd[3])
{
	int i, v;
	float newa;
	out[0] = (unsigned char)service;
	for (i = 0; i < 3; i++)
	{
		newa = (float)(target[i] - lastcmd[i] * (360.0/65536));
		v = newa >= 0 ? (int)(newa*(65536.0f/360.0f) + 0.5f) & 65535 : (int)(newa*(65536.0f/360.0f) - 0.5f) & 65535;
		out[1+i*2] = (unsigned char)(v & 255);
		out[2+i*2] = (unsigned char)(v >> 8);
	}
}
// The REC-only context of a delta row: target float32 bits, lastcmd shorts, outgoing packet sequence.
static inline void AC_DeltaContext(char *out, size_t size, const float target[3], const short lastcmd[3],
	unsigned int lastseq, unsigned int seq)
{	// P1865: target bits, lastcmd shorts, the command sequence lastcmd came from, outgoing packet sequence
	unsigned int b[3];
	memcpy(b, target, sizeof(b));
	snprintf(out, size, "%08x%08x%08x %04x%04x%04x %u %u", b[0], b[1], b[2],
		(unsigned short)lastcmd[0], (unsigned short)lastcmd[1], (unsigned short)lastcmd[2], lastseq, seq);
}
// The ack row's tail: the first command acknowledging the carrying packet, and its angles.
static inline void AC_AckContext(char *out, size_t size, unsigned int cmdseq, const short angles[3])
{
	snprintf(out, size, "%u %04x%04x%04x", cmdseq,
		(unsigned short)angles[0], (unsigned short)angles[1], (unsigned short)angles[2]);
}
// Canonical REC row: angleack <pk> <mt> <row> <nonce> <opid> <cmdseq> <angles s16x3 hex>
static inline int AC_AckRecord(const char *line, size_t size)
{
	char text[160], pk[11], mt[11], row[11], nonce[33], op[21], seq[11], ang[13], extra[2], canonical[160];
	if (size >= sizeof(text) || memchr(line, 0, size)) return 0;
	memcpy(text, line, size); text[size] = 0;
	if (sscanf(text, "angleack %10s %10s %10s %32s %20s %10s %12s %1s", pk, mt, row, nonce, op, seq, ang, extra) != 7) return 0;
	if (!AC_U32(pk) || !AC_U32(mt) || !AC_U32(row) || !AC_Hex(nonce, 32) || !AC_Decimal(op) || !strcmp(op, "0") ||
		!AC_U32(seq) || !AC_Hex(ang, 12)) return 0;
	snprintf(canonical, sizeof(canonical), "angleack %s %s %s %s %s %s %s", pk, mt, row, nonce, op, seq, ang);
	if (size && text[size-1] == '\n') size--;
	return strlen(canonical) == size && !memcmp(line, canonical, size);
}
// The client's observation disposition for a delta: CSQC consumed it, local prediction corrected it, or direct.
static inline const char *AC_DeltaDisposition(int consumed, const float wired[3], const float corrected[3])
{
	if (consumed) return "consumed";
	if (wired[0] != corrected[0] || wired[1] != corrected[1] || wired[2] != corrected[2]) return "predicted";
	return "direct";
}
static inline void AC_Encode(char *hex, const unsigned char *bytes, size_t n)
{
	static const char digits[] = "0123456789abcdef";
	size_t i;
	for (i = 0; i < n; i++) { hex[i*2] = digits[bytes[i]>>4]; hex[i*2+1] = digits[bytes[i]&15]; }
	hex[n*2] = 0;
}
// P1865: setangledelta < 0 keeps the original ABS-only admission.
static inline int AC_ParseService(const char *text, anglecause_t *a, int anglesize, int setangle, int setangledelta)
{
	char canonical[AC_MARKER_MAX], first[3];
	unsigned char service;
	int delta;
	if (strlen(text) >= sizeof(canonical)) return 0;
	if (sscanf(text, "//ac1 %32s %20s %20s %7s %26s", a->nonce, a->op, a->basis, a->fmt, a->hex) != 5) return 0;
	delta = AC_IsDelta(a->fmt);
	if (delta ? setangledelta < 0 : !*AC_Format(anglesize)) return 0;
	if (!AC_Hex(a->nonce, 32) || !AC_Decimal(a->op) || !strcmp(a->op, "0") || !AC_U32(a->basis)) return 0;
	if (delta ? !AC_Hex(a->hex, 14) : (strcmp(a->fmt, AC_Format(anglesize)) || !AC_WireHex(a->hex, anglesize))) return 0;
	service = (unsigned char)(delta ? setangledelta : setangle);
	AC_Encode(first, &service, 1);
	if (strncmp(a->hex, first, 2)) return 0;
	snprintf(canonical, sizeof(canonical), "//ac1 %s %s %s %s %s\n", a->nonce, a->op, a->basis, a->fmt, a->hex);
	return !strcmp(text, canonical);
}
static inline int AC_Parse(const char *text, anglecause_t *a, int anglesize, int setangle)
{
	return AC_ParseService(text, a, anglesize, setangle, -1);
}
static inline int AC_Matches(const anglecause_t *a, const unsigned char *wire, size_t size, int anglesize)
{
	char hex[AC_WIRE_MAX*2+1];
	int delta = AC_IsDelta(a->fmt);
	size_t n = delta ? 7 : 1+3*anglesize;
	if (!delta && (!*AC_Format(anglesize) || strcmp(a->fmt, AC_Format(anglesize)))) return 0;
	if (size < n) return 0;
	AC_Encode(hex, wire, n);
	return !strcmp(hex, a->hex);
}
// Legacy metadata admission checks the physical span before line normalization.
// Only a terminal LF or CRLF is removed; hidden NUL/internal CR is not canonical.
static inline int AC_PhysicalLine(const char *line, size_t size, size_t *content)
{
	if (memchr(line, 0, size)) return 0;
	if (size && line[size-1] == '\n')
	{
		size--;
		if (size && line[size-1] == '\r') size--;
	}
	if (memchr(line, '\r', size) || memchr(line, '\n', size)) return 0;
	*content = size;
	return 1;
}
// Known optional REC row: it never installs physics state.
static inline int AC_RecordService(const char *line, size_t size, int setangle, int setangledelta)
{
	char text[256], pk[11], mt[11], row[11], marker[AC_MARKER_MAX], canonical[256];
	char target[25], lastcmd[13], lastseq[11], seq[11], extra[2];
	anglecause_t a;
	int anglesize, words;
	size_t canonical_size;
	unsigned int i, hi;
	if (size >= sizeof(text) || memchr(line, 0, size)) return 0;
	memcpy(text, line, size); text[size] = 0;
	words = sscanf(text, "angleop %10s %10s %10s %32s %20s %20s %7s %26s %24s %12s %10s %10s %1s", pk, mt, row,
		a.nonce, a.op, a.basis, a.fmt, a.hex, target, lastcmd, lastseq, seq, extra);
	if (words != (AC_IsDelta(a.fmt) ? 12 : 8) || !AC_U32(pk) || !AC_U32(mt) || !AC_U32(row)) return 0;
	anglesize = !strcmp(a.fmt, "qwabs1n") ? 1 : !strcmp(a.fmt, "qwabs2n") ? 2 : !strcmp(a.fmt, "qwabs4n") ? 4 : 0;
	snprintf(marker, sizeof(marker), "//ac1 %s %s %s %s %s\n", a.nonce, a.op, a.basis, a.fmt, a.hex);
	if (!AC_ParseService(marker, &a, anglesize, setangle, setangledelta)) return 0;
	if (AC_IsDelta(a.fmt))
	{	// P1865: finite float32 target bits, lastcmd shorts, a u32 packet sequence
		if (!AC_Hex(target, 24) || !AC_Hex(lastcmd, 12) || !AC_U32(lastseq) || !AC_U32(seq)) return 0;
		for (i = 0; i < 3; i++)
		{
			hi = AC_Nibble(target[i*8])*16 + AC_Nibble(target[i*8+1]);
			if ((hi & 127) == 127 && (AC_Nibble(target[i*8+2]) & 8)) return 0;
		}
		snprintf(canonical, sizeof(canonical), "angleop %s %s %s %s %s %s %s %s %s %s %s %s", pk, mt, row,
			a.nonce, a.op, a.basis, a.fmt, a.hex, target, lastcmd, lastseq, seq);
	}
	else
		// Engine snprintf aliases a void, always-terminated wrapper. Every field is
		// bounded above, so this canonical row fits without depending on its return.
		snprintf(canonical, sizeof(canonical), "angleop %s %s %s %s %s %s %s %s", pk, mt, row,
			a.nonce, a.op, a.basis, a.fmt, a.hex);
	canonical_size = strlen(canonical);
	if (size && text[size-1] == '\n') size--;
	return canonical_size == size && !memcmp(line, canonical, size);
}
static inline int AC_Record(const char *line, size_t size, int setangle)
{
	return AC_RecordService(line, size, setangle, -1);
}
#endif
