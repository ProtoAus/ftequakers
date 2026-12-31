#!/usr/bin/env python3
"""Occluders (plugins/hl2/vbsp_occluders.h, Patch 2819): python3 tools/test_vbsp_occluders.py [thousand scenes]

Builds occlusion lumps of random boxes and wedges, whole, with faces missing or two to an occluder, loads them with the
plugin's own code and looks at them from random eyes. A box it calls hidden must be hidden: each of its corners and of many
points in it has an occluder's face, one that looks at the eye, between it and the eye. Also the entity rules, the limits
on size and the lumps that must be refused.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

header = (Path(__file__).resolve().parents[1] / 'plugins/hl2/vbsp_occluders.h').read_text()
HEAD = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
typedef float vec3_t[3], vec4_t[4];
typedef unsigned char qbyte;
typedef enum {false, true} qboolean;
#define QDECL
#define countof(x) (sizeof(x)/sizeof((x)[0]))
#define min(a,b) ((a)<(b)?(a):(b))
#define max(a,b) ((a)>(b)?(a):(b))
#define DotProduct(a,b) ((a)[0]*(b)[0]+(a)[1]*(b)[1]+(a)[2]*(b)[2])
#define VectorCopy(a,b) ((b)[0]=(a)[0],(b)[1]=(a)[1],(b)[2]=(a)[2])
#define VectorSet(r,x,y,z) ((r)[0]=x,(r)[1]=y,(r)[2]=z)
#define VectorClear(a) VectorSet(a,0,0,0)
#define VectorNegate(a,b) ((b)[0]=-(a)[0],(b)[1]=-(a)[1],(b)[2]=-(a)[2])
#define VectorSubtract(a,b,c) ((c)[0]=(a)[0]-(b)[0],(c)[1]=(a)[1]-(b)[1],(c)[2]=(a)[2]-(b)[2])
#define VectorScale(a,s,b) ((b)[0]=(a)[0]*(s),(b)[1]=(a)[1]*(s),(b)[2]=(a)[2]*(s))
#define VectorMA(a,s,b,c) ((c)[0]=(a)[0]+(s)*(b)[0],(c)[1]=(a)[1]+(s)*(b)[1],(c)[2]=(a)[2]+(s)*(b)[2])
#define CrossProduct(a,b,c) ((c)[0]=(a)[1]*(b)[2]-(a)[2]*(b)[1],(c)[1]=(a)[2]*(b)[0]-(a)[0]*(b)[2],(c)[2]=(a)[0]*(b)[1]-(a)[1]*(b)[0])
#define VectorLength(a) sqrtf(DotProduct(a,a))
#define LittleLong(x) (x)
#define Q_strcasecmp strcasecmp
#define Q_strncasecmp strncasecmp
static void Q_strlcpy(char *d, const char *s, size_t n) {snprintf(d, n, "%s", s);}
static void AddPointToBounds(const vec3_t v, vec3_t mn, vec3_t mx) {for (int i=0;i<3;i++) {if (v[i]<mn[i]) mn[i]=v[i]; if (v[i]>mx[i]) mx[i]=v[i];}}
typedef struct {unsigned int fileofs, filelen; int version;} vlump_t;
enum {VLUMP_ENTITIES=0, VLUMP_OCCLUSION=9};
typedef struct {vec3_t normal; float dist;} mplane_t;
typedef struct {vec3_t position;} mvertex_t;
typedef struct {const char *name; void *meshinfo; int memgroup; size_t numplanes, numvertexes; mplane_t *planes; mvertex_t *vertexes;} model_t;
typedef struct {struct vbsp_occluders_s *occluders;} vbspinfo_t;
typedef struct {vec3_t vieworg; int recurse, capturekind; qboolean useperspective;} refdef_t;
typedef struct {int ival;} cvar_t;
static cvar_t occlusion={1}, *hl2_occlusion=&occlusion;
static qboolean VBSP_CullBox(vec3_t mn, vec3_t mx) {(void)mn;(void)mx;return false;}
static void Con_DPrintf(const char *f, ...) {(void)f;}
static void *xm(size_t n) {return calloc(1,n);}
static void *gm(int *g, size_t n) {(void)g;return calloc(1,n);}
static double secs(void) {return 0;}
static struct {void *(*Malloc)(size_t); void (*Free)(void*); void *(*GMalloc)(int*,size_t); double (*GetSeconds)(void);} pf={xm,free,gm,secs}, *plugfuncs=&pf;
static const char *tok(const char *s, char *out, size_t n, void *t)
{
	size_t l=0; (void)t; *out=0;
	while (*s && *s<=' ') s++;
	if (!*s) return NULL;
	if (*s=='"') {for (s++; *s && *s!='"'; s++) if (l+1<n) out[l++]=*s; if (*s) s++;}
	else while (*s>' ') {if (l+1<n) out[l++]=*s; s++;}
	out[l]=0; return s;
}
static struct {const char *(*ParseToken)(const char*,char*,size_t,void*);} cf={tok}, *cmdfuncs=&cf;
'''
BODY = r'''
static mplane_t planes[4096]; static mvertex_t verts[16384];
static int lump[65536], polys[4096][3], idx[16384], occs[64][3], np, nv, npl, nvt, no;
static char ents[65536];
static float rnd(float a, float b) {return a+(b-a)*(rand()/(float)RAND_MAX);}
static void begin(void) {np=nv=npl=nvt=no=0; *ents=0;}
static void face(const vec3_t *v, int n, const vec3_t inside)
{
	vec3_t a, b, c; float l;
	VectorSubtract(v[1],v[0],a); VectorSubtract(v[2],v[0],b); CrossProduct(a,b,c); l=VectorLength(c); VectorScale(c,1/l,c);
	if (DotProduct(c,inside) > DotProduct(c,v[0])) VectorNegate(c,c);
	VectorCopy(c,planes[npl].normal); planes[npl].dist=DotProduct(c,v[0]);
	polys[np][0]=nv; polys[np][1]=n; polys[np][2]=npl++; np++;
	for (int i=0;i<n;i++) {VectorCopy(v[i],verts[nvt].position); idx[nv++]=nvt++;}
}
//a box turned about z, or a wedge of it; miss: leave faces out
static void solid(int wedge, float miss)
{
	vec3_t o={rnd(-600,600),rnd(-600,600),rnd(-300,300)}, h={rnd(4,300),rnd(4,300),rnd(4,300)}, p[8], in={0,0,0};
	float t=rnd(0,6.3), c=cosf(t), s=sinf(t); int i, j;
	static const int q[6][4]={{0,1,3,2},{4,5,7,6},{0,1,5,4},{2,3,7,6},{0,2,6,4},{1,3,7,5}}, w[5][4]={{0,1,3,2},{0,1,5,4},{2,3,5,4},{0,2,4,-1},{1,3,5,-1}};
	for (i=0;i<8;i++)
	{
		float x=(i&4)?h[0]:-h[0], y=(i&2)?h[1]:-h[1], z=(i&1)?h[2]:-h[2];
		VectorSet(p[i],o[0]+x*c-y*s,o[1]+x*s+y*c,o[2]+z);
	}
	if (wedge) {vec3_t e; for (i=0;i<2;i++) {VectorSubtract(p[6+i],p[4+i],e); VectorMA(p[4+i],0.5,e,p[4+i]);}}
	for (i=0;i<(wedge?6:8);i++) VectorMA(in,1.0/(wedge?6:8),p[i],in);
	for (i=0;i<(wedge?5:6);i++)
	{
		vec3_t v[4]; int n=0;
		if (rnd(0,1)<miss) continue;
		for (j=0;j<4;j++) if ((wedge?w[i][j]:q[i][j])>=0) {VectorCopy(p[wedge?w[i][j]:q[i][j]],v[n]); n++;}
		face((const vec3_t*)v,n,in);
	}
}
static void occ(int first) {occs[no][0]=0; occs[no][1]=first; occs[no][2]=np-first; no++;}
static size_t size;
static struct vbsp_occluders_s *load(int version, int cut)
{
	static vbspinfo_t prv; static model_t mod; static qbyte file[1<<20]; vlump_t l[64]={{0}}; int n=0, i, j;
	lump[n++]=no;
	for (i=0;i<no;i++) {for (j=0;j<3;j++) lump[n++]=occs[i][j]; for (j=0;j<(version>=2?7:6);j++) lump[n++]=0;}
	lump[n++]=np; for (i=0;i<np;i++) for (j=0;j<3;j++) lump[n++]=polys[i][j];
	lump[n++]=nv; for (i=0;i<nv;i++) lump[n++]=idx[i];
	memcpy(file+1,lump,n*4); l[9].fileofs=1; l[9].filelen=n*4-cut; l[9].version=version;
	strcpy((char*)file+1+n*4,ents); l[0].fileofs=1+n*4; l[0].filelen=strlen(ents)+1;
	mod.name="test"; mod.meshinfo=&prv; mod.planes=planes; mod.numplanes=npl; mod.vertexes=verts; mod.numvertexes=nvt;
	VBSP_LoadOccluders(&mod,file,size?size:sizeof(file),l); return prv.occluders;
}
static void ent(int num, const char *more) {sprintf(ents+strlen(ents),"{\n\"occludernumber\" \"%i\"\n%s\n\"classname\" \"func_occluder\"\n}\n",num,more);}
static int crossed(const vec3_t eye, const vec3_t p)
{	//by a face that looks at the eye
	for (int i=0;i<np;i++)
	{
		const mplane_t *pl=&planes[polys[i][2]]; double a=DotProduct(pl->normal,eye)-pl->dist, b=DotProduct(pl->normal,p)-pl->dist, t; double h[3]; int k, pos=0, neg=0;
		if (a<=0||b>=0) continue;
		t=a/(a-b); for (k=0;k<3;k++) h[k]=eye[k]+(p[k]-eye[k])*t;
		for (k=0;k<polys[i][1];k++)
		{
			const float *v0=verts[idx[polys[i][0]+k]].position, *v1=verts[idx[polys[i][0]+(k+1)%polys[i][1]]].position; double e[3], f[3], c[3], d;
			VectorSubtract(v1,v0,e); VectorSubtract(h,v0,f); CrossProduct(e,f,c); d=DotProduct(c,pl->normal);
			if (d>0) pos++; else neg++;
		}
		if (!pos||!neg) return 1;
	}
	return 0;
}
int main(int argc, char **argv)
{
	int scenes=argc>1?atoi(argv[1])*1000:20000, s, i, j, k; long hid=0, found=0, tests=0;
	refdef_t r={{0}}; vbspinfo_t v;
	r.useperspective=true;
	srand(1);
	for (s=0;s<scenes;s++)
	{
		struct vbsp_occluders_s *o; int kind=s%4, n=1+rand()%3;
		begin();
		for (i=0;i<n;i++) {int f=np; solid(rand()&1,kind==1?0.3:kind==2?0.7:0); if (kind==3) solid(rand()&1,0); occ(f); ent(i,"\"StartActive\" \"1\"");}
		o=load(1+(s&1),0);
		if (!np) {assert(!o); continue;}
		assert(o && o->numpolys==np);
		v.occluders=o; for (i=0;i<3;i++) r.vieworg[i]=rnd(-900,900);
		VBSP_OccludersView(&v,&r);
		for (i=0;i<40;i++)
		{
			vec3_t c={rnd(-3000,3000),rnd(-3000,3000),rnd(-1500,1500)}, mn, mx; float h=rnd(1,60); int all=1, hidden;
			if (i&1) {const float *w=verts[rand()%nvt].position; for (k=0;k<3;k++) c[k]=r.vieworg[k]+(w[k]-r.vieworg[k])*rnd(1,3)+rnd(-60,60);}
			for (k=0;k<3;k++) {mn[k]=c[k]-h*rnd(.3,1); mx[k]=c[k]+h*rnd(.3,1);}
			hidden=VBSP_Occluded(r.vieworg,mn,mx); tests++;
			for (j=0;j<(hidden?40:8)&&all;j++)
			{
				vec3_t p; for (k=0;k<3;k++) p[k]=j<8?((j>>k)&1?mx[k]:mn[k]):rnd(mn[k],mx[k]);
				all=crossed(r.vieworg,p);
			}
			if (hidden) {if (!all) {printf("scene %i: a box called hidden can be seen\n",s); return 1;} found++;}
			hid+=all;
		}
		free(o->occ); free(o->polys); free(o->edges); free(o);
	}
	printf("%i scenes, %li boxes: %li behind occluders, %li of them left out, none in sight\n",scenes,tests,hid,found);
	assert(found>hid/4);
	//entity rules: off at the start, named by an output, named by nothing
	for (k=0;k<6;k++)
	{
		static const char *rule[]={"\"StartActive\" \"0\"","\"targetname\" \"wall\"","\"targetname\" \"other\"","\"targetname\" \"WALL2\"","","\"targetname\" \"wa\""};
		begin(); solid(0,0); occ(0); ent(0,rule[k]);
		strcat(ents,"{\n\"classname\" \"trigger_multiple\"\n\"OnTrigger\" \"wall,Toggle,,0,-1\"\n\"OnTrigger\" \"wall2\x1b" "Activate\x1b\x1b" "0\x1b-1\"\n\"message\" \"other\"\n}\n");
		assert(!!load(2,0)==(k==2||k==4||k==5));
	}
	begin(); solid(0,0); occ(0); ent(0,""); strcat(ents,"{\n\"OnTrigger\" \"x*,Kill,,0,-1\"\n}\n"); assert(load(2,0));
	begin(); solid(0,0); occ(0); assert(!load(2,0));	//no entity for it
	//lumps that must not be read past their end, or point outside
	begin(); solid(0,0); occ(0); ent(0,""); assert(!load(3,0)&&!load(0,0));
	for (i=4;i<220;i+=4) load(2,i);
	size=100; assert(!load(2,0)); size=0;	//past the file
	occs[0][1]=5; occs[0][2]=0x7fffffff; assert(!load(2,0));
	occs[0][1]=0; occs[0][2]=6; for (i=0;i<6;i++) polys[i][2]=99999; assert(!load(2,0));
	begin(); solid(0,0); occ(0); ent(0,""); for (i=0;i<nv;i++) idx[i]=-1; assert(!load(2,0));
	//no view but the main one; nothing large on screen
	begin(); {vec3_t w[4]={{100,-200,-200},{100,200,-200},{100,200,200},{100,-200,200}}, in={200,0,0}, a={300,-20,-20}, b={310,20,20}, c={120,-60,-60}, d={125,60,60}; face((const vec3_t*)w,4,in); occ(0); ent(0,"");
	v.occluders=load(2,0); VectorClear(r.vieworg); VBSP_OccludersView(&v,&r); assert(VBSP_Occluded(r.vieworg,a,b) && !VBSP_Occluded(r.vieworg,c,d));
	r.recurse=1; VBSP_OccludersView(&v,&r); assert(!VBSP_Occluded(r.vieworg,a,b)); r.recurse=0; r.capturekind=1; VBSP_OccludersView(&v,&r); assert(!VBSP_Occluded(r.vieworg,a,b)); r.capturekind=0;
	occlusion.ival=0; VBSP_OccludersView(&v,&r); assert(!VBSP_Occluded(r.vieworg,a,b)); occlusion.ival=1;
	r.vieworg[0]=400; VBSP_OccludersView(&v,&r); a[0]=-10;b[0]=0; assert(!VBSP_Occluded(r.vieworg,a,b));}	//from behind the face
	puts("PASS: hidden means hidden, entity rules, refused lumps, views and size limits");
	return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'occ'
    subprocess.run(['cc', '-std=gnu11', '-O2', '-g', '-w', '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined', '-x', 'c', '-', '-lm', '-o', exe],
                   input=HEAD+header+BODY, text=True, check=True)
    sys.exit(subprocess.run([exe, *sys.argv[1:2]], env={'ASAN_OPTIONS': 'detect_leaks=0'}).returncode)
