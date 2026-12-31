#!/usr/bin/env python3
"""LzmaDec.c with LzmaDecOpt.h (Patch 2944) against Python's own LZMA: whole streams give the same bytes, damaged and
short ones never touch a byte outside their buffers, which end at pages that may not be read or written."""
import lzma, os, random, subprocess, tempfile, unittest
from pathlib import Path

COMMON = Path(__file__).resolve().parents[1] / "engine" / "common"
HARNESS = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "LzmaDec.h"
#define PG 4096
static unsigned char *guarded(size_t n)	/* n bytes, then a page that may not be touched */
{
	size_t c = (n+PG-1)/PG*PG; unsigned char *p = mmap(0, c+PG, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
	mprotect(p+c, PG, PROT_NONE); return p+c-n;
}
static void *A(ISzAllocPtr p, size_t n) {(void)p; return malloc(n);}
static void F(ISzAllocPtr p, void *a) {(void)p; free(a);}
int main(int c, char **v)
{
	ISzAlloc al = {A, F}; FILE *f = fopen(v[1], "rb"); static unsigned char z[1<<20]; size_t n = fread(z, 1, sizeof(z), f); unsigned long long u;
	unsigned seed = atoi(v[3]), i, rounds = atoi(v[4]), whole = 0; fclose(f); memcpy(&u, z+5, 8);
	unsigned char *in = guarded(n-13), *out = guarded(u);
	srand(seed);
	for (i = 0; i <= rounds; i++)
	{
		SizeT dl = u, sl = n-13; ELzmaStatus st; int k, r;
		memcpy(in, z+13, n-13);
		if (i) for (k = rand()%4+1; k--;) in[(size_t)rand()%(n-13)] = rand();
		r = LzmaDecode(out, &dl, in, &sl, z, 5, LZMA_FINISH_ANY, &st, &al);
		if (!i) {if (r || dl != u) return 2; f = fopen(v[2], "wb"); fwrite(out, 1, u, f); fclose(f);}
		whole += !r && dl == u;
	}
	printf("%u of %u\n", whole, rounds+1);
	return c < 0;
}
'''


class LzmaDecoder(unittest.TestCase):
    def test_against_python(self):
        rng = random.Random(2944)
        with tempfile.TemporaryDirectory() as d:
            d = Path(d); (d / "h.c").write_text(HARNESS)
            subprocess.run([os.environ.get("CC", "cc"), "-O2", "-w", "-I", COMMON, "-o", d / "h", d / "h.c", COMMON / "LzmaDec.c"], check=True)
            for lc, lp, pb in ((3, 0, 2), (0, 0, 0), (4, 0, 4), (0, 4, 2), (2, 2, 1)):
                data = bytearray()
                while len(data) < 50000:
                    k = rng.randrange(4)
                    if k == 0: data += rng.randbytes(rng.randrange(1, 300))
                    elif k == 1: data += bytes([rng.randrange(256)]) * rng.randrange(1, 900)
                    elif k == 2: data += HARNESS.encode()[rng.randrange(900):][:rng.randrange(1, 500)]
                    elif data: p = rng.randrange(len(data)); data += data[p:p + rng.randrange(1, 600)]
                z = lzma.compress(data, format=lzma.FORMAT_ALONE, filters=[{"id": lzma.FILTER_LZMA1, "lc": lc, "lp": lp, "pb": pb, "dict_size": 1 << 16}])
                (d / "z").write_bytes(z[:5] + len(data).to_bytes(8, "little") + z[13:])
                r = subprocess.run([d / "h", d / "z", d / "o", "7", "300"], capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, (lc, lp, pb, r))
                self.assertEqual((d / "o").read_bytes(), bytes(data), (lc, lp, pb))


if __name__ == "__main__":
    unittest.main()
