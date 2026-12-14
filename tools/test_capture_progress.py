#!/usr/bin/env python3
"""Act the offscreen feedback and demo read-ahead paths without an encoder or GPU."""
from pathlib import Path
import subprocess
import tempfile

from test_sourcepractice_predictreset import function

CLIENT = Path(__file__).resolve().parents[1] / 'engine/client'

HARNESS = r'''
#include <stdio.h>
#include <stdarg.h>
#include <math.h>
#include <string.h>
#include <assert.h>
#include <stdbool.h>
typedef bool qboolean;
typedef unsigned long long qofs_t;
typedef struct vfs { int seekstyle; qofs_t (*Tell)(struct vfs *), (*GetLen)(struct vfs *); } vfsfile_t;
struct {vfsfile_t *demoinfile;} cls;
static int captureframe, demobuffersize, recordingdemo, reads;
static double captureframeinterval, capture_duration, capture_wall, capture_lastwall, wall;
static qofs_t demo_filelength, pos, length;
static qofs_t tell(vfsfile_t *file) { return pos; }
static qofs_t getlen(vfsfile_t *file) { ++reads; return length; }
static vfsfile_t file = {0, tell, getlen};
static char text[3][128];
static double Sys_DoubleTime(void) {return wall;}
static void Media_PreviewPanel(const char *title, const char *video, const char *eta, double frac) {
 strcpy(text[0],title); strcpy(text[1],video); if (eta) strcpy(text[2],eta);
 assert((frac >= 0) == !!strchr(video,'%'));
}
static char *va(const char *fmt, ...) {
 static char b[128]; va_list ap; va_start(ap,fmt); vsnprintf(b,sizeof(b),fmt,ap); va_end(ap);return b;
}
#define SS_SEEKABLE 0
#define VFS_GETLEN(f) ((f)->GetLen(f))
#define VFS_TELL(f) ((f)->Tell(f))
#define min(a,b) ((a)<(b)?(a):(b))
#define Q_snprintfz snprintf
#define Q_strncatz(d,s,n) strncat(d,s,(n)-strlen(d)-1)
__PRODUCTION__
static void render(double now,int frame,int paused) {
 memset(text,0,sizeof(text)); wall=now; captureframe=frame; Media_CaptureProgress(paused);
 printf("%s: %s %s\n",text[0],text[1],text[2]);
}
int main(void) {
 capture_duration=120; captureframeinterval=1.0/60;
 render(5000,1,0); assert(strstr(text[2],"Estimating"));
 render(5030,3600,0); assert(strstr(text[1],"1:00 / 2:00  50%") && strstr(text[2],"0:30"));
 render(5040,3600,1); assert(!strcmp(text[0],"PAUSED") && !*text[2]);
 render(7040,3600,0); assert(strstr(text[2],"0:30"));
 render(7070,7201,0); assert(strstr(text[1],"100%") && strstr(text[2],"Finishing"));
 capture_duration=0; render(7100,600,0); assert(!strcmp(text[1],"Video 0:10") && !*text[2]);
 recordingdemo=1; cls.demoinfile=&file; pos=length=1000; demobuffersize=750;
 render(7120,600,0); assert(strstr(text[1],"Demo file 25%") && strstr(text[2],"Est."));
 demobuffersize=500; render(7130,1200,0); assert(strstr(text[1],"Demo file 50%") && reads==1);
 file.seekstyle=2; render(7140,1800,0); assert(!*text[2] && !strchr(text[1],'%'));
 file.seekstyle=0; pos=400; assert(CL_DemoFileFraction()<0);
 demo_filelength=length=pos=0; assert(CL_DemoFileFraction()<0);
}
'''

if __name__ == '__main__':
    media = (CLIENT / 'm_mp3.c').read_text()
    demo = (CLIENT / 'cl_demo.c').read_text()
    code = function(demo, 'double CL_DemoFileFraction(void)') + '\n' + function(media, 'static void Media_CaptureProgress(qboolean paused)')
    with tempfile.TemporaryDirectory() as work:
        exe = Path(work) / 'progress'
        subprocess.run(['cc', '-std=c11', '-Wall', '-Werror', '-x', 'c', '-', '-lm', '-o', exe],
                       text=True, input=HARNESS.replace('__PRODUCTION__', code), check=True)
        subprocess.run([exe], check=True)
