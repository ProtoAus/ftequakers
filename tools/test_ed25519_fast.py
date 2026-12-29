#!/usr/bin/env python3
"""The signature code's two forms of a number against each other and against Python's: python3 tools/test_ed25519_fast.py [thousands]

common/ed25519.c holds a field element in five 51-bit limbs where the compiler has 128-bit integers (Patch 2755), and in
the sixteen 16-bit ones of Patch 417 elsewhere. Both are built from that one file and get the same keys, messages and
signatures, sound, damaged, forged and malformed: every byte and every verdict has to be the same, because a signature
that comes out otherwise is a run's receipt that nobody can check. The field alone is also held against Python's integers.
"""
from pathlib import Path
import random
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
P = 2**255 - 19
L = 2**252 + 27742317777372353535851937790883648493
D = -121665 * pow(121666, P - 2, P) % P
thousands = float(sys.argv[1]) if len(sys.argv) > 1 else 1

HEADER = r'''
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
typedef unsigned char qbyte; typedef int qboolean;
#if __STDC_VERSION__ < 202311L
enum {false, true};
#endif
#ifndef alloca
#define alloca __builtin_alloca
#endif
typedef uint32_t quint32_t; typedef uint64_t quint64_t; typedef int64_t qint64_t;
#define fte_inlinestatic static inline
#define countof(a) (sizeof(a)/sizeof((a)[0]))
typedef struct {unsigned digestsize, contextsize; void (*init)(void*); void (*process)(void*, const void*, size_t); void (*terminate)(unsigned char*, void*);} hashfunc_t;
extern hashfunc_t hash_sha2_224, hash_sha2_256, hash_sha2_384, hash_sha2_512;
'''
#one form: the file itself, and a door to its field functions
FORM = r'''
#include "quakedef.h"
#define Ed25519_FromSeed FORM(FromSeed)
#define Ed25519_Sign FORM(Sign)
#define Ed25519_Verify FORM(Verify)
#include "ed25519.c"
#ifdef WANT_FAST
#ifndef ED_FAST
#error "no 128-bit integers here: nothing to compare"
#endif
#elif defined(ED_FAST)
#error "both are the fast form"
#endif
/*op on canonical or other 32 byte numbers; the operands are first made as wide as the point code ever makes them*/
void FORM(Field)(int op, qbyte o[32], const qbyte x[32], const qbyte y[32])
{
	gf a, b, c, d;
	ed_unpack25519(a, x);
	ed_unpack25519(b, y);
	switch (op)
	{
	case 0: ed_M(c, a, b); break;
	case 1: ed_A(c, a, b); break;
	case 2: ed_Z(c, a, b); break;
	case 3: ed_M(a, a, b); ed_M(b, b, b); ed_A(a, a, a); ed_Z(c, a, b); ed_A(d, a, b); ed_M(c, c, d); break;	/*(2xy-yy)(2xy+yy)*/
	case 4: ed_Z(c, gf0, a); ed_Z(d, b, c); ed_A(c, c, b); ed_M(c, d, c); break;	/*(y+x)(y-x)*/
	case 5: ed_inv(c, a); break;
	case 6: ed_pow2523(c, a); break;
	default: ed_set(c, a); ed_sel(c, b, op & 1); break;
	}
	ed_pack25519(o, c);
	if (op < 7) o[31] |= ed_par(c)<<7;
}
'''
MAIN = r'''
#include "quakedef.h"
#define DECL(f) void f##FromSeed(qbyte*, qbyte*, const qbyte*); void f##Sign(qbyte*, const qbyte*, size_t, const qbyte*); qboolean f##Verify(const qbyte*, const qbyte*, size_t, const qbyte*); void f##Field(int, qbyte*, const qbyte*, const qbyte*);
DECL(new_) DECL(old_)
static uint64_t s = 88172645463325252ull;
static uint64_t rnd(void) {s ^= s<<13; s ^= s>>7; s ^= s<<17; return s;}
static void fill(qbyte *b, size_t n) {while (n--) *b++ = rnd()>>24;}
static long bad, verdicts, yes;
static void both(const qbyte *sig, const qbyte *m, size_t n, const qbyte *pk, const char *what)
{
	int a = !!new_Verify(sig, m, n, pk), b = !!old_Verify(sig, m, n, pk);
	verdicts++; yes += b;
	if (a != b && bad++ < 5) printf("DIFFERENT verdict %d %d on %s\n", a, b, what);
}
int main(int argc, char **argv)
{
	long i, n = atol(argv[1]);
	int k, op;
	char line[400];
	qbyte x[32], y[32], o[32], p[32];
	for (i = 0; i < n; i++)
	{
		qbyte seed[32], pk[32], sk[64], pk2[32], sk2[64], m[300], sig[64], sig2[64], w[64], v[32];
		size_t len = rnd()%sizeof(m);
		fill(seed, 32); fill(m, len);
		new_FromSeed(pk, sk, seed); old_FromSeed(pk2, sk2, seed);
		new_Sign(sig, m, len, sk); old_Sign(sig2, m, len, sk);
		if (memcmp(pk, pk2, 32) || memcmp(sk, sk2, 64) || memcmp(sig, sig2, 64)) if (bad++ < 5) printf("DIFFERENT signature %ld\n", i);
		both(sig, m, len, pk, "a sound one");
		memcpy(w, sig, 64); w[rnd()%64] ^= 1<<(rnd()&7); both(w, m, len, pk, "a damaged signature");
		memcpy(v, pk, 32); v[rnd()%32] ^= 1<<(rnd()&7); both(sig, m, len, v, "a damaged key");
		if (len) {m[rnd()%len] ^= 1; both(sig, m, len, pk, "another message");}
		if (!(i%4)) {fill(w, 64); w[63] &= 0x0f; fill(v, 32); both(w, m, len, v, "noise");}
	}
	/*from Python: "V sig key verdict" for signatures of the message "x", and "F op x y result"*/
	while (fgets(line, sizeof(line), stdin))
	{
		qbyte b[96]; char *c = line+2;
		int want = 0;
		if (*line == 'V')
		{
			for (k = 0; k < 96; k++) {unsigned u; sscanf(c + k*2 + (k >= 64), "%2x", &u); b[k] = u;}
			want = atoi(c + 194);
			both(b, (const qbyte*)"x", 1, b+64, line);
			if (new_Verify(b, (const qbyte*)"x", 1, b+64) != want && bad++ < 5) printf("Python says %d: %s", want, line);
			continue;
		}
		op = atoi(c); c = strchr(c, ' ')+1;
		for (k = 0; k < 32; k++) {unsigned u; sscanf(c+k*2, "%2x", &u); x[k] = u; sscanf(c+65+k*2, "%2x", &u); y[k] = u; sscanf(c+130+k*2, "%2x", &u); p[k] = u;}
		new_Field(op, o, x, y);
		if (memcmp(o, p, 32) && bad++ < 5) printf("field op %d is wrong: %s", op, line);
		old_Field(op, o, x, y);
		if (memcmp(o, p, 32) && bad++ < 5) printf("the old field op %d is wrong: %s", op, line);
	}
	printf("%ld keys and signatures, %ld verdicts of which %ld sound: %ld DIFFERENT\n", n, verdicts, yes, bad);
	return bad != 0;
}
'''


def hx(v):
    return v.to_bytes(32, 'little').hex()


def field(op, x, y):
    x &= 2**255 - 1
    y &= 2**255 - 1
    v = [x*y, x + y, x - y, (2*x*y - y*y)*(2*x*y + y*y), (y + x)*(y - x), pow(x % P, P - 2, P), pow(x % P, (P - 5)//8, P), y, x][op] % P
    return hx(v | ((v & 1) << 255 if op < 7 else 0))


def points():
    """keys of small order, and every spelling of a number at or over p"""
    small = []
    i = pow(2, (P - 1)//4, P)
    for y in [1, P - 1, 0]:
        small += [y, y | 1 << 255]
    # order 8: twice the point has y = 0, so x^2 = -y^2, and the curve makes that d y^4 + 2 y^2 - 1 = 0
    for r in (1, -1):
        root2 = pow(1 + D, (P + 3)//8, P)
        if root2*root2 % P != (1 + D) % P:
            root2 = root2*i % P
        if root2*root2 % P != (1 + D) % P:
            break
        y2 = (-1 + r*root2)*pow(D, P - 2, P) % P
        y = pow(y2, (P + 3)//8, P)
        if y*y % P != y2:
            y = y*i % P
        if y*y % P == y2:
            small += [y, P - y, y | 1 << 255, (P - y) | 1 << 255]
    return small + [P + k for k in range(19)] + [(P + k) | 1 << 255 for k in range(19)]


rnd = random.Random(2755)
edge = [0, 1, 2, 18, 19, 20, P - 1, P - 2, P, P + 1, P + 18, 2**255 - 1, 2**51 - 1, 2**51, 2**204, sum((2**51 - 1) << (51*k) for k in (0, 2, 4)), sum((2**51 - 1) << (51*k) for k in (1, 3))]
rows = []
for x in edge:
    for y in edge:
        rows += ['F %d %s %s %s' % (op, hx(x), hx(y), field(op, x, y)) for op in range(9)]
for _ in range(int(thousands*2000)):
    op = rnd.choice([0, 0, 1, 2, 3, 3, 4, 4, 5, 6, 7, 8]) if _ % 8 == 0 else rnd.choice([0, 1, 2, 3, 4])
    x, y = rnd.getrandbits(256), rnd.getrandbits(256)
    rows.append('F %d %s %s %s' % (op, hx(x), hx(y), field(op, x, y)))
# a key of small order or in a second spelling is refused whatever is signed: also with S = 0 and R the neutral point
for k in points():
    for sig in (hx(1) + hx(0), hx(k) + hx(0), hx(1) + hx(1), hx(1) + hx(L - 1), hx(1) + hx(L)):
        rows.append('V %s %s 0' % (sig, hx(k)))

with tempfile.TemporaryDirectory() as td:
    td = Path(td)
    (td / 'quakedef.h').write_text(HEADER)
    (td / 'main.c').write_text(MAIN)
    (td / 'form.c').write_text(FORM)
    common = root / 'engine/common'
    for opt in ('-Os', '-O2'):
        cc = ['gcc', '-std=gnu11', opt, '-ffp-contract=off', '-I', str(td), '-I', str(common)]
        subprocess.run(cc + ['-c', '-DWANT_FAST', '-DFORM(a)=new_##a', str(td / 'form.c'), '-o', str(td / 'new.o')], check=True)
        subprocess.run(cc + ['-c', '-U__SIZEOF_INT128__', '-DFORM(a)=old_##a', str(td / 'form.c'), '-o', str(td / 'old.o')], check=True)
        subprocess.run(cc + [str(td / 'main.c'), str(common / 'sha2.c'), str(td / 'new.o'), str(td / 'old.o'), '-o', str(td / 'test')], check=True)
        r = subprocess.run([str(td / 'test'), str(int(thousands*1000))], input='\n'.join(rows) + '\n', text=True, capture_output=True)
        print(opt, r.stdout.strip(), '(%d field sums from Python)' % sum(x[0] == 'F' for x in rows))
        if r.returncode:
            sys.exit(1)
