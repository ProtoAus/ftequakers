#!/usr/bin/env python3
"""Exercise the HL2 plugin's actual node marker against a full leaf walk.

No game files needed. CC=clang python3 tools/test_vbsp_marks.py
"""
import os
from pathlib import Path
import subprocess
import tempfile

src = (Path(__file__).resolve().parents[1] / 'plugins/hl2/mod_vbsp.c').read_text()
start = src.index('static qboolean VBSP_SelectMarks(')
end = src.index('\n}', src.index('static qbyte *VBSP_MarkLeaves (', start)) + 2
assert 'if ((node->visframe & vbsp_nodemask) != vbsp_nodesequence)' in src[:start]
fixture = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#define R_MAX_RECURSE 6
#define ROW 2
#define NC 13
#define NL 32
#define NN (NL-1)
typedef unsigned char qbyte;
typedef bool qboolean;
typedef struct node {int visframe,cluster; struct node *parent;} mnode_t, mleaf_t;
typedef struct {
    struct {int stamp; qbyte *row;} marks[4];
    unsigned int lastforced;
    struct {qbyte *vis,visbuf[ROW]; int viewcluster[2];} vcache[R_MAX_RECURSE];
    unsigned int *clusterfirstleaf,*clusterleafs;
} vbspinfo_t;
typedef struct {
    int numclusters,numnodes,numleafs,vis,memgroup;
    vbspinfo_t *meshinfo;
    mnode_t nodes[NN]; mleaf_t leafs[NL];
} model_t;
static struct {int recurse,forcevis; qbyte *forcedvis;} rd,*refdef=&rd;
static struct {int ival;} nv,*hl2_novis=&nv;
static int vbsp_nodesequence,vbsp_nodemask,vbsp_mark_runs,vbsp_mark_leaves;
static void *allocate(int *count,size_t n) {assert(n==ROW); ++*count; return calloc(1,n);}
static struct {void *(*GMalloc)(int*,size_t);} api={allocate},*plugfuncs=&api;
enum {PVM_REPLACE,PVM_MERGE,PVM_FAST};
static qbyte *VBSP_ClusterPVS(model_t *m,int c,qbyte (*out)[ROW],int mode)
{
    unsigned int bits = 1u<<c;
    if (mode!=PVM_MERGE) memset(*out,0,ROW);
    (*out)[0]|=bits; (*out)[1]|=bits>>8;
    return *out;
}
'''
checks = r'''
static int calls,hits,checks;
static void view(model_t *m,int level,int a,int b,int force,unsigned int bits)
{
    // Same forced buffer throughout: its address is not a cache key.
    static qbyte buf[ROW];
    int c[2]={a,b},before=vbsp_mark_runs,leaves=vbsp_mark_leaves,i;
    qbyte *row;
    bool above[NN]={0};
    buf[0]=bits; buf[1]=bits>>8;
    rd.recurse=level; rd.forcevis=force; rd.forcedvis=force==2?NULL:buf;
    row=VBSP_MarkLeaves(m,c);
    if (force==2 || (!force && (a<0 || nv.ival || !m->vis)))
    {
        assert(!row && vbsp_mark_runs==before); return;
    }
    if(!force) bits=(1u<<a)|(1u<<b);
    assert(row && (row[0]|(row[1]<<8))==(int)bits);
    ++calls;
    if(before==vbsp_mark_runs) {
        assert(leaves==vbsp_mark_leaves);
        ++hits;
    }
    for(i=0;i<NL;i++)
    {
        int k=m->leafs[i].cluster;
        bool live=k>=0 && (bits&(1u<<k));
        assert(((m->leafs[i].visframe & vbsp_nodemask)==vbsp_nodesequence)==live);
        if(live) above[(NN+i-1)/2]=true;
        ++checks;
    }
    for(i=NN-1;i>=0;i--)
    {
        assert(((m->nodes[i].visframe & vbsp_nodemask)==vbsp_nodesequence)==above[i]);
        if(i && above[i]) above[(i-1)/2]=true;
        ++checks;
    }
}
static void run(int bucketed)
{
    model_t m={.numclusters=NC,.numnodes=NN,.numleafs=NL,.vis=1};
    vbspinfo_t info={0};
    unsigned int first[NC+1]={0}, order[NL],n=0;
    int i,c,before;
    m.meshinfo=&info;
    for(i=1;i<NN;i++) m.nodes[i].parent=&m.nodes[(i-1)/2];
    for(i=0;i<NL;i++) {
        m.leafs[i].parent=&m.nodes[(NN+i-1)/2];
        m.leafs[i].cluster=(i%14)-1;
    }
    if(bucketed) {
        for(c=0;c<NC;c++) {
            for(i=0;i<NL;i++) if(m.leafs[i].cluster==c) order[n++]=i;
            first[c+1]=n;
        }
        info.clusterfirstleaf=first; info.clusterleafs=order;
    }
    before=vbsp_mark_runs;
    for(i=0;i<20;i++) {
        view(&m,0,3,3,0,0); view(&m,1,5,12,0,0);
        view(&m,1,0,0,1,0x200); view(&m,1,0,0,1,0x401);
    }
    assert(vbsp_mark_runs==before+4); // all four stayed resident
    // Reuse a recursion slot with a different pair, including deep portals.
    view(&m,7,1,2,0,0); view(&m,1,5,12,0,0); view(&m,7,1,2,0,0);
    view(&m,1,0,0,1,0x401); view(&m,0,-1,0,2,0);
    view(&m,0,-1,-1,0,0); nv.ival=1; view(&m,0,3,3,0,0); nv.ival=0;
    m.vis=0; view(&m,0,3,3,0,0); m.vis=1;
    // More than three wraps in every slot. Include empty and padded rows,
    // and changing cluster pairs in the same decompression buffer.
    for(i=0;i<1600;i++) {
        view(&m,0,i%NC,i%NC,0,0);
        view(&m,1,i%NC,(i+5)%NC,0,0);
        view(&m,2,0,0,1,(i*257u)&65535u);
        view(&m,3,0,0,1,65535u-((i*257u)&65535u));
    }
    assert(m.memgroup==4);
    for(i=0;i<4;i++) free(info.marks[i].row);
}
int main(void) {
    run(0); run(1);
    printf("PASS: %d views, %d reuses, %d independent leaf/node checks\n",calls,hits,checks);
    return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'test'
    subprocess.run([os.getenv('CC', 'cc'), '-std=c99', '-O2', '-Wall', '-Werror', '-x', 'c', '-', '-o', exe],
                   input=fixture + src[start:end] + checks, text=True, check=True)
    subprocess.run([exe], check=True)
