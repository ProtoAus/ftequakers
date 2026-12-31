#!/usr/bin/env python3
"""Stress test of the shared Vulkan memory blocks (Patch 2742): python3 tools/test_vk_memblocks.py

Takes the block functions out of vk_init.c as they are, gives them a fake device that sometimes refuses, and makes and frees
pieces at random. No two live pieces may overlap, each is aligned and inside its memory, free ranges are merged, and nothing
is left once all are freed. Runs under the address and undefined behaviour sanitizers.
"""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / 'engine/vk/vk_init.c').read_text()
start = source.index('#define VKBLOCK_SIZE')
end = source.index('\n}\n', source.index('void VK_ReleasePoolMemory(vk_poolmem_t *mem)')) + 3

HEAD = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <assert.h>
typedef int qboolean; enum{false,true}; typedef uint64_t VkDeviceSize; typedef void*VkDeviceMemory; typedef int VkResult;
#define max(a,b) ((a)>(b)?(a):(b))
#define VK_SUCCESS 0
#define VK_NULL_HANDLE 0
#define VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO 5
typedef struct {int sType; void*pNext; VkDeviceSize allocationSize; uint32_t memoryTypeIndex;} VkMemoryAllocateInfo;
typedef struct {VkDeviceSize size, alignment; uint32_t memoryTypeBits;} VkMemoryRequirements;
struct vk_mempool_s {struct vk_mempool_s *next; uint32_t memtype; VkDeviceMemory memory; VkDeviceSize gaps,memoryoffset,memorysize; int block; void *mapped; struct vk_memrange_s {VkDeviceSize ofs,size;} *freeranges; size_t numfreeranges,maxfreeranges;};
typedef struct {struct vk_mempool_s *pool; VkDeviceMemory memory; size_t size, offset;} vk_poolmem_t;
struct {struct vk_mempool_s *mempools,*memblocks; int device;} vk; struct {int ival;} vk_memblocks={1}; void*vkallocationcb;
enum {VKBLOCK_BUFFER=1, VKBLOCK_IMAGE, VKBLOCK_STAGING};
#define DebugSetName(a,b,c)
static int live, dedicated, fail; 
static VkResult vkAllocateMemory(int d,const VkMemoryAllocateInfo*i,void*c,VkDeviceMemory*m){if(fail)return -1;*m=malloc(16);live++;return 0;}
static void vkFreeMemory(int d,VkDeviceMemory m,void*c){free(m);live--;}
static VkResult vkMapMemory(int d,VkDeviceMemory m,VkDeviceSize o,VkDeviceSize s,int f,void**p){*p=m;return 0;}
static void vkUnmapMemory(int d,VkDeviceMemory m){}
#define Z_Malloc(n) calloc(1,n)
#define Z_Free free
#define Z_ReallocElements(p,e,n,s) do{size_t nn=(n);*(p)=realloc(*(p),nn*(s));memset((char*)*(p)+*(e)*(s),0xee,(nn-*(e))*(s));*(e)=nn;}while(0)
'''
TAIL = r'''
#define N 3000
static vk_poolmem_t m[N]; static int kind[N], type[N]; static size_t want[N], al[N];
static void check(void){ struct vk_mempool_s*p; for(p=vk.memblocks;p;p=p->next){ VkDeviceSize used=0,fr=0,last=0; size_t i; int k;
 for(i=0;i<p->numfreeranges;i++){assert(p->freeranges[i].size); assert(i==0||p->freeranges[i].ofs>last); last=p->freeranges[i].ofs+p->freeranges[i].size; assert(last<=p->memorysize); fr+=p->freeranges[i].size;}
 for(k=0;k<N;k++) if(m[k].pool==p){used+=m[k].size; assert(p->block==kind[k]&&(int)p->memtype==type[k]); assert(m[k].offset%al[k]==0&&m[k].size>=want[k]);
   for(i=0;i<p->numfreeranges;i++) assert(m[k].offset+m[k].size<=p->freeranges[i].ofs||m[k].offset>=p->freeranges[i].ofs+p->freeranges[i].size);}
 assert(used+fr==p->memorysize);} }
static int cmp(const void*a,const void*b){const vk_poolmem_t*x=*(vk_poolmem_t*const*)a,*y=*(vk_poolmem_t*const*)b; if(x->pool!=y->pool)return x->pool<y->pool?-1:1; return x->offset<y->offset?-1:x->offset>y->offset;}
static void overlap(void){ static vk_poolmem_t*s[N]; int n=0,k; for(k=0;k<N;k++) if(m[k].pool) s[n++]=&m[k]; qsort(s,n,sizeof(*s),cmp); for(k=1;k<n;k++) if(s[k]->pool==s[k-1]->pool) assert(s[k-1]->offset+s[k-1]->size<=s[k]->offset);}
int main(void){ long it; int k, blocks=0, big=0, peak=0; srand(7);
 for(it=0;it<300000;it++){ k=rand()%N; if(m[k].pool){VK_ReleasePoolMemory(&m[k]); assert(!m[k].pool&&!m[k].memory);} else if(rand()%3){ VkMemoryRequirements r={0}; kind[k]=1+rand()%3; type[k]=rand()%2; r.size=want[k]=(rand()%4)?1+rand()%60000:1+((size_t)rand()*7)%(12u<<20); r.alignment=al[k]=1u<<(rand()%17); fail=(rand()%500==0);
   if(!VK_BlockAlloc(kind[k],type[k],&r,&m[k])){ big++; m[k].pool=NULL; } }
  if(live>peak)peak=live; if(it%20000==0){check();overlap();} }
 for(k=0;k<N;k++) if(m[k].pool) VK_ReleasePoolMemory(&m[k]); check(); for(struct vk_mempool_s*p=vk.memblocks;p;p=p->next){blocks++; assert(p->numfreeranges==1&&p->freeranges[0].size==p->memorysize);}
 printf("ok: peak %d blocks, %d refused (big or failed), %d empty blocks kept, live %d\n",peak,big,blocks,live); while(vk.memblocks)VK_BlockFree(vk.memblocks); assert(!live); return 0;}
'''

with tempfile.TemporaryDirectory() as tmp:
    c, exe = Path(tmp, 't.c'), Path(tmp, 't')
    c.write_text(HEAD + source[start:end] + TAIL)
    subprocess.run(['gcc', '-std=gnu11', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-o', str(exe), str(c)], check=True)
    print(subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout, end='')
