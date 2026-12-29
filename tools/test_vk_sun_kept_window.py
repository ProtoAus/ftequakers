#!/usr/bin/env python3
"""P2887: a sun cascade's window in its kept world map moves with the eye.

Compiles VKBE_SunKeptWindow from vk_backend.c with r_suncascade.h and the engine's own matrices, moves the eye
from the anchor in random directions, and checks that a world point's texel in the kept map, less the window's
offset, is its texel in this frame's cell. A window centred on the anchor hides a wrong sign, so half the
offsets have to be large.
"""
import pathlib, re, subprocess, sys, tempfile

ENG = pathlib.Path(__file__).resolve().parents[1] / "engine"


def function(text, name):
    start = re.search(r"^[^\n;{}]*\b%s\s*\([^;{]*\)\s*\{" % re.escape(name), text, re.M)
    assert start, name
    depth, i = 0, text.index("{", start.start())
    while True:
        depth += {"{": 1, "}": -1}.get(text[i], 0)
        i += 1
        if not depth:
            return text[start.start():i] + "\n"


def main():
    backend = (ENG / "vk/vk_backend.c").read_text("latin1").replace("\r\n", "\n")
    maths = (ENG / "common/mathlib.c").read_text("latin1").replace("\r\n", "\n")
    window = function(backend, "VKBE_SunKeptWindow")
    if "--old" in sys.argv:  # the control: P2502's sign must fail
        assert window.count("lround(DotProduct(d, axes[1])") == 1
        window = window.replace("lround(DotProduct(d, axes[1])", "lround(-DotProduct(d, axes[1])")
    source = r"""
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef float vec3_t[3];
typedef int qboolean;
#include <stdbool.h>
#define DotProduct(a,b) ((a)[0]*(b)[0]+(a)[1]*(b)[1]+(a)[2]*(b)[2])
#define DotProduct_Double(a,b) ((double)(a)[0]*(b)[0]+(double)(a)[1]*(b)[1]+(double)(a)[2]*(b)[2])
#define VectorCopy(a,b) ((b)[0]=(a)[0],(b)[1]=(a)[1],(b)[2]=(a)[2])
#define VectorSubtract(a,b,c) ((c)[0]=(a)[0]-(b)[0],(c)[1]=(a)[1]-(b)[1],(c)[2]=(a)[2]-(b)[2])
#define VectorMA(a,s,b,c) ((c)[0]=(a)[0]+(s)*(b)[0],(c)[1]=(a)[1]+(s)*(b)[1],(c)[2]=(a)[2]+(s)*(b)[2])
#define VectorCompare(a,b) ((a)[0]==(b)[0]&&(a)[1]==(b)[1]&&(a)[2]==(b)[2])
static double realtime = 1;
static struct { unsigned int generation; } vk_sun_world;
struct vk_sun_kept { qboolean valid; unsigned int generation, side, margin; float radius, halfdepth; qboolean clampdepth; vec3_t sundir, anchor; double time; };
static float VKBE_SourceSunSetting(const char *name, float def, float lo, float hi) { return def; }
""" + function(maths, "Matrix4x4_CM_LightMatrixFromAxis") + function(maths, "Matrix4x4_CM_Orthographic") + \
        (ENG / "client/r_suncascade.h").read_text("latin1") + window + r"""
// The texel a point lands on, as the cascade pass draws it: engine clip space, Vulkan's one Y flip, a positive viewport.
static void Texel(const vec3_t p, const vec3_t origin, vec3_t axes[3], float radius, float halfdepth, int size, double out[2])
{
	float view[16], proj[16];
	vec3_t toward = {-axes[0][0], -axes[0][1], -axes[0][2]};
	double v[2], c[2];
	int i;
	Matrix4x4_CM_LightMatrixFromAxis(view, axes[2], axes[1], toward, origin);
	R_SunCascadeProjection(proj, radius, halfdepth);
	for (i = 0; i < 2; i++)
		v[i] = (double)view[i]*(p[0]-origin[0]) + (double)view[4+i]*(p[1]-origin[1]) + (double)view[8+i]*(p[2]-origin[2]);
	c[0] = proj[0]*v[0] + proj[12];
	c[1] = -(proj[5]*v[1] + proj[13]);
	out[0] = (c[0]*0.5+0.5) * size;
	out[1] = (c[1]*0.5+0.5) * size;
}
static float Rnd(float r) { return r * (2.0f*rand()/RAND_MAX - 1); }
int main(void)
{
	int n, used = 0, far = 0, bad = 0;
	srand(1);
	for (n = 0; n < 20000; n++)
	{
		const int side = 2016, margin = 192, size = side + 2*margin;
		const float radius = 148 * powf(3, rand()%4), halfdepth = radius > 1024 ? radius : 1024;
		struct vk_sun_kept k = {true};
		vec3_t axes[3], eye, origin, p;
		double kept[2], cell[2], len;
		int i, x, y;
		axes[0][0] = Rnd(1); axes[0][1] = Rnd(1); axes[0][2] = -0.2f - fabsf(Rnd(1));
		len = sqrt(DotProduct(axes[0], axes[0]));
		for (i = 0; i < 3; i++) axes[0][i] /= len;
		len = hypot(axes[0][0], axes[0][1]);
		axes[1][0] = -axes[0][1]/len; axes[1][1] = axes[0][0]/len; axes[1][2] = 0;
		axes[2][0] = axes[0][1]*axes[1][2]-axes[0][2]*axes[1][1];
		axes[2][1] = axes[0][2]*axes[1][0]-axes[0][0]*axes[1][2];
		axes[2][2] = axes[0][0]*axes[1][1]-axes[0][1]*axes[1][0];
		for (i = 0; i < 3; i++) eye[i] = Rnd(2000);
		R_SnapShadowOrigin(k.anchor, eye, axes, radius, side);
		k.side = side; k.margin = margin; k.radius = radius; k.halfdepth = halfdepth; k.time = realtime;
		VectorCopy(axes[0], k.sundir);
		for (i = 0; i < 3; i++) eye[i] += Rnd(radius * 0.15f);
		R_SnapShadowOrigin(origin, eye, axes, radius, side);
		if (!VKBE_SunKeptWindow(&k, origin, axes, radius, halfdepth, side, margin, false, &x, &y))
			continue;
		used++;
		if (abs(x - margin) > 20 && abs(y - margin) > 20)
			far++;
		if (x < 0 || y < 0 || x + side > size || y + side > size)
			bad++;
		for (i = 0; i < 3; i++) p[i] = origin[i] + Rnd(radius * 0.5f);
		Texel(p, k.anchor, axes, radius * size / side, halfdepth, size, kept);
		Texel(p, origin, axes, radius, halfdepth, side, cell);
		if (fabs(kept[0] - x - cell[0]) > 0.1 || fabs(kept[1] - y - cell[1]) > 0.1)
			bad++;
	}
	printf("%i windows, %i far off centre on both axes, %i wrong\n", used, far, bad);
	return used < 5000 || far < 2000 || bad;
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        c, exe = pathlib.Path(tmp, "t.c"), pathlib.Path(tmp, "t")
        c.write_text(source, "latin1")
        subprocess.run(["cc", "-O1", "-w", "-o", exe, c, "-lm"], check=True)
        return subprocess.run([exe]).returncode


if __name__ == "__main__":
    sys.exit(main())
