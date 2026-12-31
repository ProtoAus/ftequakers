#!/usr/bin/env python3
"""Act the real forced-posture blocks and the movement's Mover_Crouch in a C harness.

The world is open space, and the step from the stored posture to the movement's state is a stub.
This proves the button-edge counterexample, NOT a full engine/client playtest.
--source-file accepts the original sv_user.c for an expected failing control.
"""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

from test_sourcepractice_predictreset import function

ROOT = Path(__file__).resolve().parents[1]
STUB = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mover.h"
#define true 1
#define false 0
__INPUT_BITS__
#define PM_DEAD 3
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#x); exit(1); } } while(0)
typedef int qboolean;
typedef union {float _float;} eval_t;
typedef struct {int ducked, ducking, oldbuttons, onground, pm_type; float ducktime, origin[3], player_maxs[3]; struct {int buttons;} cmd;} movestate;
static movestate pmove;
static int evalc_forceduck, field_present=1;
static void *sv_player;
static eval_t value;
static eval_t *field(void *vm, void *player, const char *name, int type, int *cache) {
 (void)vm;(void)player;(void)name;(void)type;(void)cache;return field_present ? &value : NULL;
}
static struct {eval_t *(*GetEdictFieldValue)(void*,void*,const char*,int,int*);} api={field}, *svprogfuncs=&api;
#define ev_float 1
static void PMPlayer_PutBox(void) {pmove.player_maxs[2]=pmove.ducked ? 54 : 72;}
static void open_sweep(void *ctx,const vec3_t from,const vec3_t to,const mover_box_t *box,int why,mover_hit_t *out) {
 (void)ctx;(void)from;(void)box;(void)why;memset(out,0,sizeof(*out));out->share=1;out->ent=MOVER_NO_ENT;memcpy(out->end,to,sizeof(vec3_t));
}
static int open_through(void *ctx,mover_body_t *b,const vec3_t to,mover_hit_t *out) {open_sweep(ctx,b->origin,to,&b->box,0,out);return 0;}
static int open_contents(void *ctx,const vec3_t point) {(void)ctx;(void)point;return 0;}
static int open_fits(void *ctx,const vec3_t at,const mover_box_t *box) {(void)ctx;(void)at;(void)box;return 1;}
static const mover_world_t world={NULL,open_sweep,open_through,open_contents,open_fits};
static mover_state_t body;
static int fresh;
static void restore(int state) {
 value._float=(float)state;
 __RESTORE__
 CHECK(value._float==(field_present ? 0 : state));
 PMPlayer_PutBox();
}
static void predicted_restore_flags(int state, int flags) {
 struct {int flags,forceduck;} in={flags,state}, *input=&in;
 movestate *move=&pmove;
 __PREINPUT__
 PMPlayer_PutBox();
}
static void predicted_restore(int state) {predicted_restore_flags(state,PMPI_DUCK);}
static void setup(int grounded, int held) {
 fresh=1;
 memset(&pmove,0,sizeof(pmove));field_present=1;
 pmove.onground=grounded;pmove.origin[2]=100;memset(&body,0,sizeof(body));
 pmove.ducked=held;pmove.oldbuttons=BUTTON_JUMP|BUTTON_ATTACK|(held?BUTTON_DUCK:0);
 pmove.cmd.buttons=BUTTON_JUMP|BUTTON_DUCK;
 PMPlayer_PutBox();
}
static void step(void) {
 mover_rules_t r;mover_input_t in;
 memset(&r,0,sizeof(r));memset(&in,0,sizeof(in));
 r.tick_s=0.008f;r.height_stand=72;r.height_crouch=54;r.crouch_feet_up=9;r.crouch_down_ms=400;r.crouch_up_ms=200;r.box_width=32;r.floor_gap=2;
 if(fresh) { /* the stored posture is read once, right after the restore */
  fresh=0;body.low_box=pmove.ducked;body.crouch=pmove.ducked?MOVER_CROUCH_DOWN:MOVER_CROUCH_STANDING;
  body.held=(pmove.oldbuttons&BUTTON_DUCK)?MOVER_KEY_CROUCH:0;body.on_floor=pmove.onground;body.floor_ent=pmove.onground?0:MOVER_NO_ENT;
  body.floor_normal[2]=1;body.grip=1;memcpy(body.origin,pmove.origin,sizeof(vec3_t));
 }
 in.keys=(pmove.cmd.buttons&BUTTON_DUCK)?MOVER_KEY_CROUCH:0;
 Mover_Crouch(&body,&in,&r,&world);
 body.held=in.keys;pmove.ducked=body.low_box;memcpy(pmove.origin,body.origin,sizeof(vec3_t));PMPlayer_PutBox();
}
int main(void) {
 float origin[2], height[2];int held,ground,pred;movestate before;
 setup(0,1);before=pmove;field_present=0;restore(1);
 CHECK(!memcmp(&before,&pmove,sizeof(pmove)));field_present=1; /* absent optional field is inert */
 setup(0,1);before=pmove;predicted_restore_flags(1,0);
 CHECK(!memcmp(&before,&pmove,sizeof(pmove))); /* unselected duck payload is inert */
 for(pred=0;pred<2;pred++)
 for(ground=0;ground<2;ground++) {
  for(held=0;held<2;held++) {
   setup(ground,held);if(pred)predicted_restore(1);else restore(1);
   CHECK((pmove.oldbuttons&(BUTTON_JUMP|BUTTON_ATTACK))==(BUTTON_JUMP|BUTTON_ATTACK)); /* preserve unrelated history */
   for(int i=0;i<64;i++)step();
   CHECK(pmove.ducked);
   origin[held]=pmove.origin[2];height[held]=pmove.player_maxs[2];
  }
  CHECK(origin[0]==origin[1]&&height[0]==height[1]);
  CHECK(origin[0]==(ground?100:109)&&height[0]==54);
 }
 setup(0,1);restore(2);step();CHECK(pmove.origin[2]==100&&pmove.ducked); /* no second crouch shift */
 pmove.cmd.buttons=BUTTON_JUMP;step();CHECK(pmove.origin[2]==91&&!pmove.ducked); /* ordinary air unduck */
 puts("PASS production input bits, absent/unselected restore, authoritative + predicted forced-posture and Mover_Crouch: held-before vs pressed-after, ground/air, other latches, crouched restore, release");
 return 0;
}
'''


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--cc', default='C:/msys64/ucrt64/bin/gcc.exe')
    parser.add_argument('--source-file', type=Path)
    parser.add_argument('--preinput-source-file', type=Path)
    parser.add_argument('--work-dir', type=Path)
    args = parser.parse_args()
    sv = (args.source_file or ROOT / 'engine/server/sv_user.c').read_text()
    marker = 'eval_t *ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_forceduck"'
    restore = function(sv, marker)
    preinput = (args.preinput_source_file or ROOT / 'engine/common/pmove.c').read_text()
    branch = function(preinput, 'if (input->flags & PMPI_DUCK)')
    header = (ROOT / 'engine/common/pmove.h').read_text()
    bits = []
    for name in ('BUTTON_ATTACK', 'BUTTON_JUMP', 'BUTTON_DUCK', 'PMPI_DUCK'):
        value = re.search(r'^#define\s+' + name + r'\s+([0-9]+)\b', header, re.M)
        if value is None:
            raise RuntimeError('production input constant is not a numeric definition: ' + name)
        bits.append('#define ' + name + ' ' + value.group(1))
    source = STUB.replace('__INPUT_BITS__', '\n'.join(bits)).replace('__RESTORE__', restore).replace('__PREINPUT__', branch)
    with tempfile.TemporaryDirectory(prefix='save-duck-', dir=args.work_dir) as folder:
        folder = Path(folder)
        cfile, exe = folder / 'check.c', folder / 'check.exe'
        cfile.write_text(source)
        subprocess.run([args.cc, '-std=c99', '-Wall', '-Wextra', '-Werror', '-DMOVER_STANDALONE', '-I' + str(ROOT / 'engine/common'),
                        str(ROOT / 'engine/common/mover_crouch.c'), str(cfile), '-o', str(exe), '-lm'], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    main()
