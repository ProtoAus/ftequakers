#!/usr/bin/env python3
"""The triangle clippers against the ones before Patch 2747: python3 tools/test_bih_triangle.py [millions]

Takes BIH_ClipToTriangle and BIH_TestToTriangle out of com_bih.c, and the older pair out of tag patch-2727, and gives both
the same traces: every bit of the trace and of the probe globals has to come out the same. The movement code, and every
recording made with it, rests on that.

Then bih_turnback (Patch 3063), the switch for a box that is not square: a prop's triangle turned, tilted and rolled, against
the same triangle turned beforehand; and where it is turned by right angles, against the square pieces of the box without the
switch, which are right there. Without the switch both must fail, or the test would show nothing.
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
new = (root / 'engine/common/com_bih.c').read_text()
old = subprocess.run(['git', '-C', str(root), 'show', 'patch-2727:engine/common/com_bih.c'], capture_output=True, text=True, check=True).stdout


def clippers(text, prefix):
    start = min(i for i in (text.find('static int BIH_TriangleBevels('), text.find('static qboolean BIH_TriangleBevel(')) if i > 0)
    end = text.index('tr->trace.contents |= info->contents;\n}\n', text.index('static void BIH_TestToTriangle(')) + 41
    body = text[start:end]
    skip = body.index('static void BIH_RenderWinding(')
    body = body[:skip] + body[body.index('static void BIH_ClipToTriangle('):]
    return re.sub(r'\b(BIH_\w+|bihtriplanes_t)\b', prefix + r'\1', body)


macros = new[new.index('#define boxdist(dist,plane)'):new.index('#define\tDIST_EPSILON')]
HEAD = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#define fte_restrict __restrict
#define countof(a) (sizeof(a)/sizeof((a)[0]))
typedef int qboolean; enum {false, true}; typedef float vec3_t[3]; typedef float vecV_t[4]; typedef unsigned index_t;
typedef struct {vec3_t normal; float dist; unsigned char type, signbits, pad[2];} mplane_t;
struct bihbox_s {vec3_t min, max;};
typedef struct {int c;} q2csurface_holder; static const q2csurface_holder nullsurface;
typedef struct {float fraction, truefraction; vec3_t endpos; mplane_t plane; const int *surface; unsigned contents; qboolean startsolid, allsolid;} trace_t;
struct bihtrace_s {struct bihbox_s bounds, size; vec3_t up, capsulesize; qboolean boxrotated, turnback; vec3_t boxaxis[3];
	enum {shape_ispoint, shape_isbox, shape_iscapsule} shape; vec3_t startpos, endpos; trace_t trace;};
struct bihdata_s {unsigned contents; struct {index_t *indexes; vecV_t *xyz;} tri;};
static struct {int ival;} pm_trisoup_bevels = {1};
struct probe {int plane, kind, idx[3], seq, surf; unsigned contents; void *model; vec3_t norm, tri[3], org;} pr;
#define bih_probe_plane pr.plane
#define bih_probe_kind pr.kind
#define bih_probe_idx pr.idx
#define bih_probe_seq pr.seq
#define bih_probe_contents pr.contents
#define bih_probe_model pr.model
#define bih_probe_norm pr.norm
#define bih_probe_tri pr.tri
#define bih_probe_modelorg pr.org
static char bih_probe_surf[4];
static int bih_turnback;
#define min(a,b) ((a)<(b)?(a):(b))
#define max(a,b) ((a)>(b)?(a):(b))
#define DotProduct(x,y) ((x)[0]*(y)[0]+(x)[1]*(y)[1]+(x)[2]*(y)[2])
#define VectorSubtract(a,b,c) ((c)[0]=(a)[0]-(b)[0],(c)[1]=(a)[1]-(b)[1],(c)[2]=(a)[2]-(b)[2])
#define VectorCopy(a,b) ((b)[0]=(a)[0],(b)[1]=(a)[1],(b)[2]=(a)[2])
#define VectorNegate(a,b) ((b)[0]=-(a)[0],(b)[1]=-(a)[1],(b)[2]=-(a)[2])
#define VectorClear(a) ((a)[0]=(a)[1]=(a)[2]=0)
#define DIST_EPSILON (0.03125)
static void CrossProduct(const vec3_t a, const vec3_t b, vec3_t c) {c[0]=a[1]*b[2]-a[2]*b[1]; c[1]=a[2]*b[0]-a[0]*b[2]; c[2]=a[0]*b[1]-a[1]*b[0];}
static long roots;
static float VectorNormalize(vec3_t v) {float l=sqrt(DotProduct(v,v)); roots++; if (l) {float i=1/l; v[0]*=i; v[1]*=i; v[2]*=i;} return l;}
'''
TEST = r'''
static unsigned long long rs=88172645463325252ull;
static unsigned rnd(void) {rs^=rs<<13; rs^=rs>>7; rs^=rs<<17; return rs>>16;}
static float fr(float a, float b) {return a+(b-a)*(rnd()&0xffffff)/16777216.f;}
typedef void (*clip_t)(struct bihtrace_s *, const struct bihdata_s *);
//The trace of a box standing straight in the world, against a triangle given in the axes of its prop. straight: the prop's turn is taken out first.
static trace_t one(vecV_t *v, vec3_t axis[3], int straight, const float *s, const float *e, const float *half)
{
	vecV_t w[3]; index_t ix[3]={0,1,2}; struct bihdata_s d={1,{ix,straight?w:v}}; struct bihtrace_s t; int i, j; float reach; clip_t clip=new_BIH_TestToTriangle;
	memset(&t,0,sizeof(t)); t.shape=shape_isbox; t.trace.fraction=t.trace.truefraction=1; t.boxrotated=!straight; t.turnback=t.boxrotated && bih_turnback;
	for (i=0; i<3; i++) for (j=0; j<3; j++) {w[i][j]=v[i][0]*axis[0][j]+v[i][1]*axis[1][j]+v[i][2]*axis[2][j]; t.boxaxis[j][i]=axis[i][j];}
	for (j=0; j<3; j++)
	{
		t.size.max[j]=half[j]; t.size.min[j]=-half[j]; if (s[j]!=e[j]) clip=new_BIH_ClipToTriangle;
		t.startpos[j]=straight?s[j]:DotProduct(s,axis[j]); t.endpos[j]=straight?e[j]:DotProduct(e,axis[j]);
	}
	for (j=0; j<3; j++)
	{
		reach=straight?half[j]:half[0]*fabs(axis[j][0])+half[1]*fabs(axis[j][1])+half[2]*fabs(axis[j][2]);
		t.bounds.min[j]=min(t.startpos[j],t.endpos[j])-reach-1; t.bounds.max[j]=max(t.startpos[j],t.endpos[j])+reach+1;
	}
	clip(&t,&d); if (!straight && t.trace.surface) {float n[3]; VectorCopy(t.trace.plane.normal,n); for (j=0; j<3; j++) t.trace.plane.normal[j]=n[0]*axis[0][j]+n[1]*axis[1][j]+n[2]*axis[2][j];}
	return t.trace;
}
static int turned(long n)
{
	long i, hits=0, bad[2]={0,0}, pieces=0, piecebad[2]={0,0}; int j, k, on; float worst=0;
	pm_trisoup_bevels.ival=1;
	for (i=0; i<n; i++)
	{
		vecV_t v[3]={{0}}; vec3_t axis[3], s, e, c, half={fr(.5f,16),fr(.5f,16),fr(4,36)}; float a[3], len=0, size=fr(8,200); int right=rnd()&1; trace_t want, got;
		for (j=0; j<3; j++) a[j]=right?1.5707963267948966*(j==0?rnd()&3:0):(rnd()&1)&&j?0:fr(0,6.2831853f);
		{	//turn, tilt and roll, one after the other
			float m[3][3]={{1,0,0},{0,1,0},{0,0,1}}, q[3][3]; for (k=0; k<3; k++) {int x=k==0?0:k==1?0:1, y=k==0?1:2, r; float C=cos(a[k]), S=sin(a[k]); if (right) {C=rint(C); S=rint(S);} memcpy(q,m,sizeof(q)); for (r=0; r<3; r++) {q[x][r]=C*m[x][r]+S*m[y][r]; q[y][r]=C*m[y][r]-S*m[x][r];} memcpy(m,q,sizeof(m));}
			memcpy(axis,m,sizeof(m));
		}
		for (k=0; k<3; k++) for (j=0; j<3; j++) v[k][j]=fr(-size,size);
		if (rnd()&1) half[rnd()&1]=16;
		{float u=fr(0,1), w=fr(0,1-u), p[3]; for (j=0; j<3; j++) p[j]=v[0][j]*(1-u-w)+v[1][j]*u+v[2][j]*w; for (j=0; j<3; j++) c[j]=p[0]*axis[0][j]+p[1]*axis[1][j]+p[2]*axis[2][j];}
		for (j=0; j<3; j++) {s[j]=c[j]+fr(-50,50); e[j]=(i&7)?s[j]+fr(-40,40):s[j]; len+=(e[j]-s[j])*(e[j]-s[j]);} len=sqrt(len);
		bih_turnback=0; want=one(v,axis,1,s,e,half); hits+=want.fraction<1;
		for (on=0; on<2; on++)
		{
			bih_turnback=on; got=one(v,axis,0,s,e,half);
			if (got.startsolid!=want.startsolid || fabs(got.fraction-want.fraction)*len>.02f || (got.fraction<1 && DotProduct(got.plane.normal,want.plane.normal)<.999f && fabs(got.fraction-want.fraction)*len>.001f)) bad[on]++;
			else if (on) worst=max(worst,fabs(got.fraction-want.fraction)*len);
		}
		if (!right || !(i&7)) continue;
		{	//square pieces side by side cover the box
			int l=half[0]<half[1], m=ceil(half[l]/half[!l]), solid=0; float sq=half[!l], best=1, ph[3]={sq,sq,half[2]};
			bih_turnback=0; for (k=0; k<m; k++) {vec3_t ps, pe; float o=m==1?0:(half[l]-sq)*(2.f*k/(m-1)-1); VectorCopy(s,ps); VectorCopy(e,pe); ps[l]+=o; pe[l]+=o; got=one(v,axis,0,ps,pe,ph); solid|=got.startsolid; best=min(best,got.truefraction);}	//where they touch: how far before that they stop depends on the plane, and at an edge two pieces name two
			pieces++; for (on=0; on<2; on++) {bih_turnback=on; got=one(v,axis,0,s,e,half); if (got.startsolid!=solid || (!solid && fabs(got.truefraction-best)*len>.02f)) piecebad[on]++;}
		}
	}
	printf("%s: turned props, %ld traces, %ld hit: %ld differ from the triangle turned beforehand (at most %.4f units), %ld of %ld from the square pieces; without the switch %ld and %ld\n",
		bad[1]<=n/10000 && piecebad[1]<=pieces/10000 && bad[0]>n/20 && piecebad[0]>pieces/100?"ok":"FAILED",n,hits,bad[1],worst,piecebad[1],pieces,bad[0],piecebad[0]);
	return !(bad[1]<=n/10000 && piecebad[1]<=pieces/10000 && bad[0]>n/20 && piecebad[0]>pieces/100 && hits>n/50);
}
int main(int argc, char **argv)
{
	long n=atof(argv[1])*1000000, i, hits=0, solid=0, ro=0, rn=0; int j, k;
	for (i=0; i<n; i++)
	{
		vecV_t xyz[3]={{0}}; index_t ix[3]={0,1,2}; struct bihdata_s d={1u<<(rnd()&15), {ix, xyz}}; struct bihtrace_s a, b; struct probe pa, pb; long r;
		float size=(rnd()&1)?fr(4,40):fr(40,600), org=(rnd()&3)?0:fr(-30000,30000); int grid=rnd()&3; vec3_t c;
		memset(&a,0,sizeof(a)); memset(&pr,0,sizeof(pr));
		for (k=0; k<3; k++) for (j=0; j<3; j++) {xyz[k][j]=org+fr(-size,size); if (grid==0) xyz[k][j]=rint(xyz[k][j]/8)*8;}	//grid: axial edges and flat, even degenerate triangles
		if (!(rnd()&7)) {j=rnd()%3; xyz[1][j]=xyz[2][j]=xyz[0][j];}	//lies in an axis plane
		if (!(rnd()&15)) VectorCopy(xyz[0],xyz[1]);
		k=rnd()%16; a.shape=k==0?shape_ispoint:k==1?shape_iscapsule:shape_isbox;
		for (j=0; j<3; j++) {a.size.max[j]=(rnd()&1)?(j==2?36:16):fr(1,40); a.size.min[j]=-a.size.max[j];}
		if (a.shape==shape_ispoint) {VectorClear(a.size.max); VectorClear(a.size.min);}
		a.up[2]=1; a.capsulesize[0]=16; a.capsulesize[1]=a.capsulesize[2]=20;
		if (a.shape==shape_isbox && !(rnd()&3)) {float y=fr(0,6.3f); a.boxrotated=true; a.boxaxis[0][0]=cos(y); a.boxaxis[0][1]=sin(y); a.boxaxis[1][0]=-sin(y); a.boxaxis[1][1]=cos(y); a.boxaxis[2][2]=1;}
		//a start at a point of the triangle, pushed off by about the box, so that most traces graze it
		{float u=fr(0,1), v=fr(0,1-u), p; for (j=0; j<3; j++) {c[j]=xyz[0][j]*(1-u-v)+xyz[1][j]*u+xyz[2][j]*v; p=(rnd()&1)?a.size.max[j]:-a.size.max[j]; switch(rnd()&7) {case 0: break; case 1: p*=1.5f; break; case 2: p=fr(-90,90); break; case 3: p+=0.03125f; break; case 4: p+=fr(-.1f,.1f); break; default: p*=fr(0,1.2f);} a.startpos[j]=c[j]+p;}}
		k=rnd()&7;
		for (j=0; j<3; j++) a.endpos[j]=a.startpos[j]+(k==0?0:k<3?fr(-.5f,.5f):k<6?fr(-8,8):fr(-80,80));
		if (k==6) for (j=0; j<3; j++) a.endpos[j]=c[j];
		for (j=0; j<3; j++) {a.bounds.min[j]=fmin(a.startpos[j],a.endpos[j])+a.size.min[j]; a.bounds.max[j]=fmax(a.startpos[j],a.endpos[j])+a.size.max[j];}
		if (a.boxrotated) for (j=0; j<3; j++) {a.bounds.min[j]-=60; a.bounds.max[j]+=60;}
		a.trace.fraction=1; a.trace.truefraction=(rnd()&1)?1:fr(0,1); pm_trisoup_bevels.ival=!!(rnd()&15);
		b=a; r=roots;
		if (rnd()&3) {old_BIH_ClipToTriangle(&a,&d); ro+=roots-r; r=roots; pa=pr; memset(&pr,0,sizeof(pr)); new_BIH_ClipToTriangle(&b,&d); rn+=roots-r;}
		else {old_BIH_TestToTriangle(&a,&d); ro+=roots-r; r=roots; pa=pr; memset(&pr,0,sizeof(pr)); new_BIH_TestToTriangle(&b,&d); rn+=roots-r;}
		pb=pr; hits+=pa.seq; solid+=a.trace.startsolid;
		if (memcmp(&a,&b,sizeof(a)) || memcmp(&pa,&pb,sizeof(pa))) {printf("differs at %ld: fraction %.9g %.9g solid %i %i plane %i %i\n",i,a.trace.fraction,b.trace.fraction,a.trace.startsolid,b.trace.startsolid,pa.plane,pb.plane); return 1;}
	}
	printf("ok: %ld traces, %ld hit, %ld start inside, 0 differ; normals made: %.2f a trace before, %.2f now\n",n,hits,solid,ro/(double)n,rn/(double)n);
	if (hits<n/50 || solid<n/50) return 1;
	return turned(n/10+1000);
}
'''
code = HEAD + macros + clippers(old, 'old_') + '\n' + clippers(new, 'new_') + TEST
with tempfile.TemporaryDirectory() as tmp:
    c, exe = Path(tmp, 't.c'), Path(tmp, 't')
    c.write_text(code)
    subprocess.run(['gcc', '-std=gnu11', '-O2', '-ffp-contract=off', '-w', '-o', exe, c, '-lm'], check=True)
    sys.exit(subprocess.run([exe, sys.argv[1] if len(sys.argv) > 1 else '5']).returncode)
