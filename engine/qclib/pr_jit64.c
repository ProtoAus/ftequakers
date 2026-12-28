/*
pr_jit64.c: 64-bit x86 machine code for 32-bit-statement progs (FTESurf). Included by pr_exec.c.

A function is compiled the first time it is called, so the code that runs lies together. The interpreter stays the reference: anything
not handled here, and every failed check, leaves the machine code at that same statement and PR_ExecuteCode32 repeats it, so errors and
warnings are its own. A QC call never nests on the C stack: prinst.pr_stack stays the only call stack, with the machine code's return
address beside the statement's, so threads, aborts and the debugger find what they always found.

A function's own slots (parm_start, locals) are put back when it returns. The compiler's temporaries lie behind every variable and are
shared by all functions; one that no function reads before writing it, nor after a call it was written before, is as good as its own. A
value written to either and read only before the next call or the end of the block stays in a register; if the code leaves early it is
written first.
*/
#include <stddef.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#ifdef __linux__
#ifndef __USE_GNU
#define __USE_GNU	//pr_exec.c wants dladdr
#endif
#include <dlfcn.h>
#endif

typedef struct {int *G; prstack_t *frame; void *anchor; char *strings; int *locals; void *numed; int runaway, act;} j64ctx_t;
enum {J64_BAIL = 1, J64_LEAVE, J64_RESUME};
typedef struct {int s; unsigned ofs;} j64cont_t;
typedef struct {unsigned body, entry; int ncont; j64cont_t *cont;} j64fn_t;
struct jit64_s
{
	progfuncs_t *pf; progstate_t *ps; const dstatement32_t *st; int ns, nf, ng;
	int *G; char *strings; unsigned char *flag; int *fend; j64fn_t *fn; int tmp, *map;	//tmp: the first temporary; map: J64_Liveness
	unsigned char *mem; size_t memsize; void **tab; void **pool;	//tab: a function's entry, in the page(s) before the code
	unsigned char *code; unsigned hot, hotend, cold, coldend;
	unsigned bst[9], bailp, leavep, lazyp, lazyfail; int (*enter)(void *target, j64ctx_t *c);
	unsigned long long nenter, nbail; unsigned ncomp, nel, neln, nst; double tcomp, tmax, tnew; int unwind, kmax;
};
#define SF_WRITTEN 1	//some statement writes it
#define SF_ADDR 2	//inside something whose address is taken
#define SF_IMM 4	//an immediate, or a function's or field's own global: never written
#define SF_FNC 8
#define SF_SHARED 64	//one function's own, and another reads it: the words beside a one-word argument, a local nobody set
#define SF_NAMED 32	//a variable of the source: crash traces show it
enum {JP_BUILTINS, JP_SLOW, JP_STRCMP, JP_LAZY, JP_COUNT};
#define ONEF 0x3f800000

#define J64_ANCH (offsetof(progfuncs_t, inst.pr_depth)+64)
#define OI(f) ((int)offsetof(progfuncs_t, inst.f)-(int)J64_ANCH)
#define OF(f) ((int)offsetof(progfuncs_t, funcs.f)-(int)J64_ANCH)
#define FR(f) ((int)offsetof(prstack_t, f))
#define ED(f) ((int)offsetof(edictrun_t, f))
enum {AX,CX,DX,BX,SP,BP,SI,DI,R8,R9,R10,R11,R12,R13,R14,R15};
enum {CC_B=2,CC_AE=3,CC_E=4,CC_NE=5,CC_BE=6,CC_A=7,CC_S=8,CC_P=10,CC_NP=11,CC_L=12,CC_GE=13,CC_LE=14,CC_G=15};

//what a statement reads and writes, in words
typedef struct {unsigned char ra, rb, rc, wb, wc, kind;} j64acc_t;
enum {K_ALU, K_CALL, K_RET, K_GOTO, K_IF, K_SLOW, K_UNK};
static j64acc_t J64_Acc(unsigned op)
{
#define A(ra,rb,rc,wb,wc,k) {j64acc_t r = {ra,rb,rc,wb,wc,k}; return r;}
	switch(op)
	{
	case OP_ADD_F: case OP_SUB_F: case OP_MUL_F: case OP_DIV_F: case OP_BITAND_F: case OP_BITOR_F:
	case OP_EQ_F: case OP_NE_F: case OP_LT_F: case OP_GT_F: case OP_LE_F: case OP_GE_F: case OP_AND_F: case OP_OR_F:
	case OP_EQ_I: case OP_NE_I: case OP_LT_I: case OP_GT_I: case OP_LE_I: case OP_GE_I: case OP_AND_I: case OP_OR_I:
	case OP_ADD_I: case OP_SUB_I: case OP_MUL_I: case OP_BITAND_I: case OP_BITOR_I: case OP_BITXOR_I:
	case OP_EQ_E: case OP_NE_E: case OP_EQ_FNC: case OP_NE_FNC: case OP_EQ_S: case OP_NE_S: case OP_ADD_PIW:
		A(1,1,0,0,1,K_ALU)
	case OP_ADD_V: case OP_SUB_V: A(3,3,0,0,3,K_ALU)
	case OP_MUL_V: A(3,3,0,0,1,K_ALU)
	case OP_MUL_FV: A(1,3,0,0,3,K_ALU)
	case OP_MUL_VF: case OP_DIV_VF: A(3,1,0,0,3,K_ALU)
	case OP_NOT_F: case OP_NOT_ENT: case OP_NOT_I: case OP_CONV_ITOF: case OP_CONV_FTOI: A(1,0,0,0,1,K_ALU)
	case OP_STORE_F: case OP_STORE_ENT: case OP_STORE_FLD: case OP_STORE_S: case OP_STORE_I: case OP_STORE_FNC: case OP_STORE_P: A(1,0,0,1,0,K_ALU)
	case OP_STORE_V: A(3,0,0,3,0,K_ALU)
	case OP_LOAD_F: case OP_LOAD_FLD: case OP_LOAD_ENT: case OP_LOAD_S: case OP_LOAD_FNC: case OP_LOAD_I: case OP_LOAD_P:
	case OP_LOADP_F: case OP_LOADP_FLD: case OP_LOADP_ENT: case OP_LOADP_S: case OP_LOADP_FNC: case OP_LOADP_I: A(1,1,0,0,1,K_ALU)
	case OP_LOAD_V: case OP_LOADP_V: A(1,1,0,0,3,K_ALU)
	case OP_STOREF_F: case OP_STOREF_I: case OP_STOREF_S: A(1,1,1,0,0,K_ALU)
	case OP_STOREF_V: A(1,1,3,0,0,K_ALU)
	case OP_STOREP_F: case OP_STOREP_I: case OP_STOREP_ENT: case OP_STOREP_FLD: case OP_STOREP_S: case OP_STOREP_FNC: A(1,1,1,0,0,K_ALU)
	case OP_STOREP_V: A(3,1,1,0,0,K_ALU)
	case OP_GLOBALADDRESS: A(0,1,0,0,1,K_ALU)
	case OP_LOADA_F: case OP_LOADA_I: case OP_LOADA_FLD: case OP_LOADA_ENT: case OP_LOADA_S: case OP_LOADA_FNC: A(0,1,0,0,1,K_ALU)
	case OP_LOADA_V: A(0,1,0,0,3,K_ALU)
	case OP_BOUNDCHECK: A(1,0,0,0,0,K_ALU)
	case OP_GOTO: A(0,0,0,0,0,K_GOTO)
	case OP_IFNOT_I: case OP_IF_I: case OP_IFNOT_F: case OP_IF_F: A(1,0,0,0,0,K_IF)
	case OP_DONE: case OP_RETURN: A(3,0,0,0,0,K_RET)
	case OP_CALL0: case OP_CALL1: case OP_CALL2: case OP_CALL3: case OP_CALL4: case OP_CALL5: case OP_CALL6: case OP_CALL7: case OP_CALL8: A(1,0,0,0,0,K_CALL)
	case OP_CALL1H: A(1,3,0,0,0,K_CALL)
	case OP_CALL2H: case OP_CALL3H: case OP_CALL4H: case OP_CALL5H: case OP_CALL6H: case OP_CALL7H: case OP_CALL8H: A(1,3,3,0,0,K_CALL)
	//done by J64_Slow, a C function
	case OP_NOT_V: A(3,0,0,0,1,K_SLOW)
	case OP_NOT_S: case OP_NOT_FNC: case OP_RAND0: A(1,0,0,0,1,K_SLOW)
	case OP_EQ_V: case OP_NE_V: A(3,3,0,0,1,K_SLOW)
	case OP_STORE_IF: case OP_STORE_FI: A(1,0,0,1,0,K_SLOW)
	case OP_ADD_FI: case OP_ADD_IF: case OP_SUB_FI: case OP_SUB_IF: case OP_MUL_IF: case OP_MUL_FI: case OP_DIV_IF: case OP_DIV_FI:
	case OP_LT_IF: case OP_LT_FI: case OP_GT_IF: case OP_GT_FI: case OP_LE_IF: case OP_LE_FI: case OP_GE_IF: case OP_GE_FI:
	case OP_EQ_IF: case OP_EQ_FI: case OP_NE_IF: case OP_NE_FI: case OP_AND_IF: case OP_AND_FI: case OP_OR_IF: case OP_OR_FI:
	case OP_BITAND_IF: case OP_BITAND_FI: case OP_BITOR_IF: case OP_BITOR_FI: case OP_LSHIFT_I: case OP_RSHIFT_I: case OP_DIV_I: case OP_ADDRESS: case OP_LOADP_C:
		A(1,1,0,0,1,K_SLOW)
	case OP_ADDSTOREP_F: case OP_SUBSTOREP_F: case OP_MULSTOREP_F: A(1,1,0,0,1,K_SLOW)
	case OP_ADDSTOREP_V: case OP_SUBSTOREP_V: A(3,1,0,0,3,K_SLOW)
	case OP_MULSTOREP_VF: A(1,1,0,0,3,K_SLOW)
	case OP_BITSETSTOREP_F: A(1,1,0,0,0,K_SLOW)
	default: A(0,0,0,0,0,K_UNK)
	}
#undef A
}

static const char *J64_Str(progfuncs_t *progfuncs, int s) {return PR_StringToNative(&progfuncs->funcs, s);}
static int J64_StrCmp(progfuncs_t *progfuncs, int a, int b)	//what OP_NE_S works out, as an int
{
	if (a == b) return 0;
	if (!a) return !!*J64_Str(progfuncs, b);
	if (!b) return !!*J64_Str(progfuncs, a);
	return strcmp(J64_Str(progfuncs, a), J64_Str(progfuncs, b));
}
//the rarer statements, each as execloop.h has it; nonzero: let the interpreter do it
static int J64_Slow(progfuncs_t *progfuncs, int s)
{
	const dstatement32_t *st = pr_statements32+s;
	float *glob = pr_globals;
	eval_t *a = (eval_t*)&glob[st->a], *b = (eval_t*)&glob[st->b], *c = (eval_t*)&glob[st->c], *ptr;
	edictrun_t *ed; int i; float f;
	switch(st->op)
	{
	case OP_NOT_V: c->_float = (float)(!a->_vector[0] && !a->_vector[1] && !a->_vector[2]); return 0;
	case OP_NOT_S: c->_float = (float)(!(a->string) || !*PR_StringToNative(&progfuncs->funcs, a->string)); return 0;
	case OP_NOT_FNC: c->_float = (float)(!(a->function & ~0xff000000)); return 0;
	case OP_RAND0: c->_float = (rand ()&0x7fff) / ((float)0x8000); return 0;
	case OP_EQ_V: c->_float = (float)(a->_vector[0]==b->_vector[0] && a->_vector[1]==b->_vector[1] && a->_vector[2]==b->_vector[2]); return 0;
	case OP_NE_V: c->_float = (float)(a->_vector[0]!=b->_vector[0] || a->_vector[1]!=b->_vector[1] || a->_vector[2]!=b->_vector[2]); return 0;
	case OP_STORE_IF: b->_float = (float)a->_int; return 0;
	case OP_STORE_FI: b->_int = (int)a->_float; return 0;
	case OP_ADD_FI: c->_float = a->_float + (float)b->_int; return 0;
	case OP_ADD_IF: c->_float = (float)a->_int + b->_float; return 0;
	case OP_SUB_FI: c->_float = a->_float - (float)b->_int; return 0;
	case OP_SUB_IF: c->_float = (float)a->_int - b->_float; return 0;
	case OP_MUL_IF: c->_float = (a->_int * b->_float); return 0;
	case OP_MUL_FI: c->_float = (a->_float * b->_int); return 0;
	case OP_DIV_IF: c->_float = (a->_int / b->_float); return 0;
	case OP_DIV_FI: c->_float = (a->_float / b->_int); return 0;
	case OP_LT_IF: c->_int = a->_int < b->_float; return 0;
	case OP_LT_FI: c->_int = a->_float < b->_int; return 0;
	case OP_GT_IF: c->_int = a->_int > b->_float; return 0;
	case OP_GT_FI: c->_int = a->_float > b->_int; return 0;
	case OP_LE_IF: c->_int = a->_int <= b->_float; return 0;
	case OP_LE_FI: c->_int = a->_float <= b->_int; return 0;
	case OP_GE_IF: c->_int = a->_int >= b->_float; return 0;
	case OP_GE_FI: c->_int = a->_float >= b->_int; return 0;
	case OP_EQ_IF: c->_int = a->_int == b->_float; return 0;
	case OP_EQ_FI: c->_int = a->_float == b->_int; return 0;
	case OP_NE_IF: c->_int = a->_int != b->_float; return 0;
	case OP_NE_FI: c->_int = a->_float != b->_int; return 0;
	case OP_AND_IF: c->_int = a->_int && b->_float; return 0;
	case OP_AND_FI: c->_int = a->_float && b->_int; return 0;
	case OP_OR_IF: c->_int = a->_int || b->_float; return 0;
	case OP_OR_FI: c->_int = a->_float || b->_int; return 0;
	case OP_BITAND_IF: c->_int = a->_int & (int)b->_float; return 0;
	case OP_BITAND_FI: c->_int = (int)a->_float & b->_int; return 0;
	case OP_BITOR_IF: c->_int = a->_int | (int)b->_float; return 0;
	case OP_BITOR_FI: c->_int = (int)a->_float | b->_int; return 0;
	case OP_LSHIFT_I: c->_int = (int)((unsigned)a->_int << (b->_int & 31)); return 0;
	case OP_RSHIFT_I: c->_int = a->_int >> (b->_int & 31); return 0;
	case OP_DIV_I: c->_int = !b->_int?0:(b->_int == -1 && a->_int == (int)0x80000000)?0x7fffffff:a->_int / b->_int; return 0;
	case OP_ADDRESS:
		if ((unsigned)a->edict >= (unsigned)sv_num_edicts) return 1;
		ed = PROG_TO_EDICT_PB(progfuncs, a->edict);
		if (!ed || ed->readonly) return 1;
		i = b->_int + progfuncs->funcs.fieldadjust;
		if ((unsigned)i*4 >= ed->fieldsize) return 1;
		progfuncs->funcs.entwritten[a->edict] = true;
		c->_int = (char*)((int*)edvars(ed) + i) - progfuncs->funcs.stringtable;
		return 0;
	case OP_LOADP_C:
		i = (unsigned int)a->_int + (int)b->_float;
		if ((unsigned int)i >= prinst.addressableused-1) return 1;
		c->_float = *(unsigned char*)(progfuncs->funcs.stringtable+i);
		return 0;
#define WP(n) i = b->_int; if ((unsigned int)i-1 >= prinst.addressableused-1-(n)) return 1; ptr = (eval_t*)(progfuncs->funcs.stringtable+i)
	case OP_ADDSTOREP_F: WP(4); c->_float = ptr->_float += a->_float; return 0;
	case OP_SUBSTOREP_F: WP(4); c->_float = ptr->_float -= a->_float; return 0;
	case OP_MULSTOREP_F: WP(4); c->_float = ptr->_float *= a->_float; return 0;
	case OP_ADDSTOREP_V: WP(12); for (i = 0; i < 3; i++) c->_vector[i] = ptr->_vector[i] += a->_vector[i]; return 0;
	case OP_SUBSTOREP_V: WP(12); for (i = 0; i < 3; i++) c->_vector[i] = ptr->_vector[i] -= a->_vector[i]; return 0;
	case OP_MULSTOREP_VF: WP(12); f = a->_float; for (i = 0; i < 3; i++) c->_vector[i] = ptr->_vector[i] *= f; return 0;
	case OP_BITSETSTOREP_F: WP(4); ptr->_float = (int)ptr->_float | (int)a->_float; return 0;
#undef WP
	}
	return 1;
}

//------------------------------------------------------------------ the emitter
#define NIR 6	//registers that hold slots: these, and xmm2-xmm15. eax, ecx, xmm0 and xmm1 are for the statement at hand
static const unsigned char j64_ir[NIR] = {DX,SI,DI,R8,R9,R10};
typedef struct {int slot; unsigned char dirty; unsigned use;} j64reg_t;
typedef struct {unsigned at; int s, n, run; struct {int slot; signed char r, x;} d[NIR+14];} j64cold_t;
typedef struct
{
	struct jit64_s *j; unsigned char *p, *base; int first, end, k; const mfunction_t *f;
	j64reg_t r[16], x[16]; unsigned tick; int entslot;	//r11: that slot's edict
	unsigned char *lab, *elide; unsigned *ofs, *old; int pass;
	j64cold_t *cold; int ncold; struct {unsigned at; int to, small;} *fix; int nfix;
	int flslot, flbool; unsigned char *flpos;	//the flags say whether this slot is zero
} em_t;
#define B(v) (*e->p++ = (unsigned char)(v))
static void D4(em_t *e, int v) {memcpy(e->p, &v, 4); e->p += 4;}
//[pfx] [rex] op modrm for reg, [base+disp]; op > 0xff: 0f xx
static void MB(em_t *e, int pfx, int w, int op, int reg, int base, int disp)
{
	int rex = (w?8:0)|((reg&8)?4:0)|((base&8)?1:0), d8 = disp >= -128 && disp <= 127, mod = (!disp && (base&7) != BP)?0:d8?1:2;
	if (pfx) B(pfx);
	if (rex) B(0x40|rex);
	if (op > 0xff) B(0x0f);
	B(op); B(mod<<6|(reg&7)<<3|(base&7));
	if ((base&7) == SP) B(0x24);
	if (mod == 1) B(disp); else if (mod == 2) D4(e, disp);
}
static void MX(em_t *e, int pfx, int w, int op, int reg, int base, int index, int scale, int disp)	//[base+index<<scale+disp]
{
	int rex = (w?8:0)|((reg&8)?4:0)|((index&8)?2:0)|((base&8)?1:0), mod = (!disp && (base&7) != BP)?0:(disp >= -128 && disp <= 127)?1:2;
	if (pfx) B(pfx);
	if (rex) B(0x40|rex);
	if (op > 0xff) B(0x0f);
	B(op); B(mod<<6|(reg&7)<<3|4); B(scale<<6|(index&7)<<3|(base&7));
	if (mod == 1) B(disp); else if (mod == 2) D4(e, disp);
}
static void RR(em_t *e, int pfx, int w, int op, int reg, int rm)
{
	int rex = (w?8:0)|((reg&8)?4:0)|((rm&8)?1:0);
	if (pfx) B(pfx);
	if (rex) B(0x40|rex);
	if (op > 0xff) B(0x0f);
	B(op); B(0xc0|(reg&7)<<3|(rm&7));
}
#define MG(pfx,op,reg,slot) MB(e,pfx,0,op,reg,BX,(slot)*4)
static void RIP(em_t *e, int w, int op, int reg, void *at)	//op reg,[rip+..]
{
	if (w || (reg&8)) B(0x40|(w?8:0)|((reg&8)?4:0));
	B(op); B((reg&7)<<3|5); D4(e, (int)((unsigned char*)at-(e->p+4)));
}
static void ALUI(em_t *e, int w, int ext, int r, int v)	//add(0) or(1) and(4) sub(5) cmp(7) r,imm
{
	if (w || (r&8)) B(0x40|(w?8:0)|((r&8)?1:0));
	if (v >= -128 && v <= 127) {B(0x83); B(0xc0|ext<<3|(r&7)); B(v);}
	else if (r == AX) {B(ext<<3|5); D4(e, v);}
	else {B(0x81); B(0xc0|ext<<3|(r&7)); D4(e, v);}
}
static void ALUMI(em_t *e, int ext, int base, int disp, int v)	//op dword [base+disp],imm
{
	int s = v >= -128 && v <= 127;
	MB(e, 0, 0, s?0x83:0x81, ext, base, disp);
	if (s) B(v); else D4(e, v);
}
static void MOVRI(em_t *e, int r, int v) {if (!v) {RR(e,0,0,0x31,r,r); return;} if (r&8) B(0x41); B(0xb8|(r&7)); D4(e, v);}
static void MOVMI(em_t *e, int slot, int v) {MG(0,0xc7,0,slot); D4(e, v);}
static void JMPP(em_t *e, int op, unsigned to) {B(op); D4(e, (int)(to-(unsigned)(e->p+4-e->base)));}	//e8 call, e9 jmp

static void c_store(em_t *e, int x, int r, int slot) {if (x) MG(0xf3,0x111,r,slot); else MG(0,0x89,r,slot);}
static void c_drop(em_t *e, int slot)
{
	int i;
	for (i = 0; i < NIR; i++) if (e->r[j64_ir[i]].slot == slot) {e->r[j64_ir[i]].slot = -1; e->r[j64_ir[i]].dirty = 0;}
	for (i = 2; i < 16; i++) if (e->x[i].slot == slot) {e->x[i].slot = -1; e->x[i].dirty = 0;}
	if (e->entslot == slot) e->entslot = -1;
}
static void c_clear(em_t *e)
{
	int i;
	for (i = 0; i < 16; i++) {e->r[i].slot = -1; e->r[i].dirty = 0;}
	for (i = 0; i < 16; i++) {e->x[i].slot = -1; e->x[i].dirty = 0;}
	e->entslot = -1; e->flslot = -1;
}
static void c_dropdirty(em_t *e)	//after a branch: what was only in a register is dead on both sides
{
	int i;
	for (i = 0; i < 16; i++) if (e->r[i].dirty) {e->r[i].slot = -1; e->r[i].dirty = 0;}
	for (i = 0; i < 16; i++) if (e->x[i].dirty) {e->x[i].slot = -1; e->x[i].dirty = 0;}
}
static void c_flush(em_t *e, int slot, int n)	//those slots into memory
{
	int i;
	for (i = 0; i < 16; i++) if (e->r[i].dirty && e->r[i].slot >= slot && e->r[i].slot < slot+n) {c_store(e, 0, i, e->r[i].slot); e->r[i].dirty = 0;}
	for (i = 0; i < 16; i++) if (e->x[i].dirty && e->x[i].slot >= slot && e->x[i].slot < slot+n) {c_store(e, 1, i, e->x[i].slot); e->x[i].dirty = 0;}
}
static int mine(em_t *e, int slot) {return (slot >= e->j->tmp || (slot >= e->f->parm_start && slot < e->f->parm_start+e->f->locals)) && !(e->j->flag[slot]&SF_ADDR);}
static void c_alias(em_t *e)	//something was written through a pointer
{
	int i;
	for (i = 0; i < 16; i++) if (e->r[i].slot >= 0 && !mine(e, e->r[i].slot)) e->r[i].slot = -1;
	for (i = 0; i < 16; i++) if (e->x[i].slot >= 0 && !mine(e, e->x[i].slot)) e->x[i].slot = -1;
	if (e->entslot >= 0 && !mine(e, e->entslot)) e->entslot = -1;
}
static int newr(em_t *e)
{
	int i, b = -1;
	for (i = 0; i < NIR; i++)
	{
		int r = j64_ir[i];
		if (e->r[r].slot < 0 && e->r[r].use != e->tick) {b = r; break;}
		if (b < 0 || e->r[r].use < e->r[b].use) b = r;
	}
	if (e->r[b].dirty) c_store(e, 0, b, e->r[b].slot);
	e->r[b].slot = -1; e->r[b].dirty = 0; e->r[b].use = e->tick;
	return b;
}
static int newx(em_t *e)
{
	int i, b = -1;
	for (i = 2; i < 16; i++)
	{
		if (e->x[i].slot < 0 && e->x[i].use != e->tick) {b = i; break;}
		if (b < 0 || e->x[i].use < e->x[b].use) b = i;
	}
	if (e->x[b].dirty) c_store(e, 1, b, e->x[b].slot);
	e->x[b].slot = -1; e->x[b].dirty = 0; e->x[b].use = e->tick;
	return b;
}
static int fr(em_t *e, int slot) {int i; for (i = 0; i < NIR; i++) if (e->r[j64_ir[i]].slot == slot) {e->r[j64_ir[i]].use = e->tick; return j64_ir[i];} return -1;}
static int fx(em_t *e, int slot) {int i; for (i = 2; i < 16; i++) if (e->x[i].slot == slot) {e->x[i].use = e->tick; return i;} return -1;}
static int isimm(em_t *e, int slot) {return (e->j->flag[slot]&(SF_IMM|SF_WRITTEN|SF_ADDR)) == SF_IMM;}
static int ri(em_t *e, int slot)	//the slot in an int register, remembered
{
	int r = fr(e, slot), x;
	if (r >= 0) return r;
	x = fx(e, slot); r = newr(e);
	if (x >= 0) RR(e,0x66,0,0x17e,x,r);
	else if (isimm(e, slot)) MOVRI(e, r, e->j->G[slot]);
	else MG(0,0x8b,r,slot);
	e->r[r].slot = slot;
	return r;
}
static void li(em_t *e, int r, int slot)	//into eax or ecx, not remembered
{
	int q = fr(e, slot), x;
	if (q >= 0) {RR(e,0,0,0x8b,r,q); return;}
	x = fx(e, slot);
	if (x >= 0) RR(e,0x66,0,0x17e,x,r);
	else if (isimm(e, slot)) MOVRI(e, r, e->j->G[slot]);
	else MG(0,0x8b,r,slot);
}
static int rx(em_t *e, int slot)
{
	int x = fx(e, slot), r;
	if (x >= 0) return x;
	r = fr(e, slot); x = newx(e);
	if (r >= 0) RR(e,0x66,0,0x16e,x,r); else MG(0xf3,0x110,x,slot);
	e->x[x].slot = slot;
	return x;
}
static void lx(em_t *e, int x, int slot)	//into a scratch or new xmm register
{
	int q = fx(e, slot), r;
	if (q >= 0) {if (q != x) RR(e,0,0,0x128,x,q); return;}
	r = fr(e, slot);
	if (r >= 0) RR(e,0x66,0,0x16e,x,r); else MG(0xf3,0x110,x,slot);
}
static void opx(em_t *e, int pfx, int op, int x, int slot)	//op x,slot: from a register if it is in one
{
	int q = fx(e, slot), r;
	if (q < 0 && (r = fr(e, slot)) >= 0 && e->r[r].dirty) q = rx(e, slot);
	if (q >= 0) RR(e,pfx,0,op,x,q); else MG(pfx,op,x,slot);
}
static void opi(em_t *e, int op, int r, int slot)	//op r,slot (the r,r/m form)
{
	int q = fr(e, slot);
	if (q < 0 && fx(e, slot) >= 0 && e->x[fx(e, slot)].dirty) q = ri(e, slot);
	if (q >= 0) RR(e,0,0,op,r,q); else MG(0,op,r,slot);
}
static void setr(em_t *e, int s, int slot, int r)	//slot = that register
{
	c_drop(e, slot); e->r[r].slot = slot; e->r[r].use = e->tick;
	if (e->elide[s-e->first]) e->r[r].dirty = 1; else {e->r[r].dirty = 0; c_store(e, 0, r, slot);}
}
static void setx(em_t *e, int s, int slot, int x)
{
	c_drop(e, slot); e->x[x].slot = slot; e->x[x].use = e->tick;
	if (e->elide[s-e->first]) e->x[x].dirty = 1; else {e->x[x].dirty = 0; c_store(e, 1, x, slot);}
}
static void coldjump(em_t *e, int cc, int s, int run)	//jump there when the interpreter must take over at s
{
	j64cold_t c; int i;
	c.s = s; c.n = 0; c.run = run;
	for (i = 0; i < 16; i++) if (e->r[i].dirty) {c.d[c.n].slot = e->r[i].slot; c.d[c.n].r = i; c.d[c.n++].x = 0;}
	for (i = 0; i < 16; i++) if (e->x[i].dirty) {c.d[c.n].slot = e->x[i].slot; c.d[c.n].r = i; c.d[c.n++].x = 1;}
	B(0x0f); B(0x80|cc); c.at = e->p-e->base; D4(e, 0);
	e->cold[e->ncold++] = c;
}
static void bailnow(em_t *e, int s) {c_flush(e, 0, 0x7fffffff); MOVRI(e, DX, s); JMPP(e, 0xe9, e->j->bailp);}
static void jumpto(em_t *e, int cc, int to)	//cc < 0: always
{
	int small, i = to-e->first;
	unsigned at = e->p-e->base;
	if (e->ofs[i] != ~0u) small = (int)(e->ofs[i]-at) > -120;	//back: known
	else small = e->pass && e->old[i]-e->old[-1] < 118;	//ahead: by the first pass, whose code is never shorter
	if (cc < 0) B(small?0xeb:0xe9); else if (small) B(0x70|cc); else {B(0x0f); B(0x80|cc);}
	e->fix[e->nfix].at = e->p-e->base; e->fix[e->nfix].to = i; e->fix[e->nfix++].small = small;
	if (small) B(0); else D4(e, 0);
}
static void cpy(em_t *e, int db, int dd, int sb, int sd, int n)	//n words; not for overlapping ones
{
	if (n > 40)
	{	//rsi, rdi, ecx: nothing is cached where this is used
		MB(e,0,1,0x8d,SI,sb,sd); MB(e,0,1,0x8d,DI,db,dd); MOVRI(e, CX, n); B(0xf3); B(0xa5);
		return;
	}
	for (; n >= 4; n -= 4, dd += 16, sd += 16) {MB(e,0,0,0x110,0,sb,sd); MB(e,0,0,0x111,0,db,dd);}
	if (n >= 2) {MB(e,0xf3,0,0x17e,0,sb,sd); MB(e,0x66,0,0x1d6,0,db,dd); n -= 2; dd += 8; sd += 8;}
	if (n) {MB(e,0,0,0x8b,AX,sb,sd); MB(e,0,0,0x89,AX,db,dd);}
}
static void copy3(em_t *e, int s, int to, int from, int elide)	//glob to glob, a word after another: a wider load just after narrower stores waits for them
{
	int i, r, x;
	if (to == from) return;
	if (from == 0 && to == 1) {c_flush(e, 0, 1); MG(0,0x8b,AX,0); for (i = 1; i < 4; i++) {c_drop(e, i); MG(0,0x89,AX,i);} return;}	//OP_DONE: each reads what the last wrote
	if (to-from < 3 && from-to < 3) {c_flush(e, from, 3); elide = 0;}
	for (i = 0; i < 3; i++)
	{
		if (elide) {x = newx(e); lx(e, x, from+i); setx(e, s, to+i, x);}
		else if ((x = fx(e, from+i)) >= 0) {c_drop(e, to+i); c_store(e, 1, x, to+i);}
		else if ((r = fr(e, from+i)) >= 0) {c_drop(e, to+i); c_store(e, 0, r, to+i);}
		else if (isimm(e, from+i)) {c_drop(e, to+i); MOVMI(e, to+i, e->j->G[from+i]);}
		else {c_drop(e, to+i); MG(0,0x8b,AX,from+i); MG(0,0x89,AX,to+i);}
	}
}
static void hcall(em_t *e, int s, int fn, int a, int b, int nb)	//eax = fn(progfuncs, a, b): the cache is written back and forgotten
{
	c_flush(e, 0, 0x7fffffff);
	MB(e,0,0,0xc7,0,R13,OI(pr_xstatement)); D4(e, s);	//for its warnings
#ifdef _WIN32
	if (nb) {MG(0,0x8b,DX,a); MG(0,0x8b,R8,b);} else MOVRI(e, DX, a);
	MB(e,0,1,0x8d,CX,R13,-(int)J64_ANCH);
#else
	if (nb) {MG(0,0x8b,SI,a); MG(0,0x8b,DX,b);} else MOVRI(e, SI, a);
	MB(e,0,1,0x8d,DI,R13,-(int)J64_ANCH);
#endif
	RIP(e, 0, 0xff, 2, &e->j->pool[fn]);
	c_clear(e);
	MB(e,0,0,0x83,7,R13,OF(debug_trace)); B(0); coldjump(e, CC_NE, s, 0);	//it warned: the interpreter traces the rest of the function
}
static int nextif(em_t *e, int s, int slot)	//0, or how the next statement branches on this one's result, which nothing else reads
{
	unsigned op;
	if (s+1 >= e->end || e->lab[s+1-e->first] || !e->elide[s-e->first] || e->j->st[s+1].a != slot) return 0;
	op = e->j->st[s+1].op;
	if (op != OP_IF_I && op != OP_IF_F && op != OP_IFNOT_I && op != OP_IFNOT_F) return 0;
	if (s+1+e->j->st[s+1].b < e->first || s+1+e->j->st[s+1].b >= e->end) return 0;
	return (op == OP_IF_I || op == OP_IF_F)?1:-1;
}
static void runcheck(em_t *e, int s, int from, int to)	//loops are counted where they jump back
{
	if (to > from) return;
	MB(e,0,0,0xff,1,SP,32); coldjump(e, CC_E, s, 1);
}
static void branch(em_t *e, int s, int how, int cc)	//the next statement's branch, on condition cc being this one's truth
{
	int to = s+1+e->j->st[s+1].b;
	if (cc == 0x100 || cc == 0x101)
	{	//float equality: ZF and not PF
		int t = (cc == 0x100) == (how > 0);
		if (t) {unsigned char *q; B(0x7a); q = e->p; B(0); jumpto(e, CC_E, to); *q = e->p-q-1;}
		else {jumpto(e, CC_P, to); jumpto(e, CC_NE, to);}
	}
	else jumpto(e, how > 0?cc:cc^1, to);
	c_dropdirty(e);
}
static void boolr(em_t *e, int s, int slot, int r) {setr(e, s, slot, r); e->flslot = slot; e->flbool = 1; e->flpos = e->p;}
static void edict(em_t *e, int s, int slot, int store)	//r11 = the edict in slot, eax = its number if storing
{
	int r;
	if (e->entslot == slot && !store) return;
	r = ri(e, slot);
	if (e->entslot != slot)
	{
		MB(e,0,0,0x3b,r,R12,0); coldjump(e, CC_AE, s, 0);
		MB(e,0,1,0x8b,R11,R13,OI(edicttable)); MX(e,0,1,0x8b,R11,R11,r,3,0);
		e->entslot = slot;
	}
	if (store)
	{
		RR(e,0,1,0x85,R11,R11); coldjump(e, CC_E, s, 0);
		MB(e,0,0,0x83,7,R11,ED(readonly)); B(0); coldjump(e, CC_NE, s, 0);
	}
}
static int field(em_t *e, int s, int slot, int v, int store)	//rcx = its fields; the value's offset in bytes, or -1: [rcx+rax*4]
{
	int adj = e->j->pf->funcs.fieldadjust;
	if (isimm(e, slot))
	{
		int i = e->j->G[slot]+adj;
		if (i >= 0 && i < 0x100000)
		{
			ALUMI(e, 7, R11, ED(fieldsize), (i+(store?0:v))*4); coldjump(e, store?CC_BE:CC_B, s, 0);
			MB(e,0,1,0x8b,CX,R11,ED(fields));
			return i*4;
		}
	}
	li(e, AX, slot);
	if (adj) ALUI(e, 0, 0, AX, adj);
	MB(e,0,0,0x8d,CX,AX,store?0:v); RR(e,0,0,0xc1,4,CX); B(2);
	MB(e,0,0,0x3b,CX,R11,ED(fieldsize)); coldjump(e, store?CC_AE:CC_A, s, 0);
	MB(e,0,1,0x8b,CX,R11,ED(fields)); RR(e,0,1,0x63,AX,AX);
	return -1;
}
static void rcxmem(em_t *e, int pfx, int op, int reg, int d, int i) {if (d >= 0) MB(e,pfx,0,op,reg,CX,d+i*4); else MX(e,pfx,0,op,reg,CX,AX,2,i*4);}
static void ptr(em_t *e, int s, int a, int b, int bytes, int write)	//eax = glob[a]+glob[b]*4, checked
{
	if (isimm(e, b)) {li(e, AX, a); if (e->j->G[b]) ALUI(e, 0, 0, AX, e->j->G[b]*4);}
	else {int r = ri(e, b); li(e, AX, a); MX(e,0,0,0x8d,AX,AX,r,2,0);}
	if (write) {MB(e,0,0,0x8d,CX,AX,-1); ALUI(e, 1, 0, CX, bytes+1);} else MB(e,0,1,0x8d,CX,AX,bytes);
	MB(e,0,1,0x3b,CX,R13,OI(addressableused)); coldjump(e, CC_AE, s, 0);
}
static void J64_Call(em_t *e, int s, const dstatement32_t *st, j64acc_t ac)
{
	struct jit64_s *j = e->j; progfuncs_t *progfuncs = j->pf; int argc = st->op >= OP_CALL1H?(int)st->op-(OP_CALL1H-1):(int)st->op-OP_CALL0, n = j->G[st->a];
	if ((j->flag[st->a]&(SF_FNC|SF_WRITTEN|SF_ADDR)) != SF_FNC || n <= 0 || n >= j->nf) {bailnow(e, s); c_clear(e); return;}
	if (j->ps->functions[n].first_statement <= 0 && -j->ps->functions[n].first_statement >= externs->numglobalbuiltins) {bailnow(e, s); c_clear(e); return;}
	if (ac.rc) copy3(e, s, 7, st->c, 0);
	if (ac.rb) copy3(e, s, 4, st->b, 0);
	c_clear(e);
	MOVRI(e, DX, s);
	if (j->ps->functions[n].first_statement <= 0) {MOVRI(e, CX, -j->ps->functions[n].first_statement); JMPP(e, 0xe8, j->bst[argc]);}
	else if (j->fn[n].entry) JMPP(e, 0xe8, j->fn[n].entry);
	else {MOVRI(e, CX, n); RIP(e, 0, 0xff, 2, &j->tab[n]);}
}

static void J64_Statement(em_t *e, int s, int *live, int *skip)
{
	struct jit64_s *j = e->j; const dstatement32_t *st = j->st+s; j64acc_t ac = J64_Acc(st->op); int a = st->a, b = st->b, c = st->c, r, q, x, i, how, d;
	e->tick++;
	if (ac.kind == K_ALU && ac.wc == 3 && ((ac.ra == 3 && a != c && abs(a-c) < 3) || (ac.rb == 3 && b != c && abs(b-c) < 3))) ac.kind = K_UNK;	//half over its own input: nothing makes these
	if (ac.kind == K_UNK) {bailnow(e, s); c_clear(e); *live = 0; return;}
	if (ac.kind == K_SLOW)
	{
		hcall(e, s, JP_SLOW, s, 0, 0);
		RR(e,0,0,0x85,AX,AX); coldjump(e, CC_NE, s, 0);
		return;
	}
	switch(st->op)
	{
	case OP_ADD_F: case OP_SUB_F: case OP_MUL_F: case OP_DIV_F:
		q = st->op == OP_ADD_F?0x158:st->op == OP_SUB_F?0x15c:st->op == OP_MUL_F?0x159:0x15e;
		if ((r = fr(e, b)) >= 0 && e->r[r].dirty) rx(e, b);
		if ((r = fr(e, a)) >= 0 && e->r[r].dirty) rx(e, a);
		fx(e, a); fx(e, b);
		x = newx(e); lx(e, x, a); opx(e, 0xf3, q, x, b); setx(e, s, c, x);
		break;
	case OP_ADD_V: case OP_SUB_V:
		q = st->op == OP_ADD_V?0x158:0x15c;
		for (i = 0; i < 3; i++) {x = newx(e); lx(e, x, a+i); opx(e, 0xf3, q, x, b+i); setx(e, s, c+i, x);}
		break;
	case OP_MUL_FV: case OP_MUL_VF: case OP_DIV_VF:
		if (st->op == OP_MUL_FV) {r = a; a = b; b = r;}
		lx(e, 1, b);
		for (i = 0; i < 3; i++)
		{
			x = newx(e);
			if (st->op == OP_DIV_VF) {lx(e, x, a+i); RR(e,0xf3,0,0x15e,x,1);} else {RR(e,0,0,0x128,x,1); opx(e, 0xf3, 0x159, x, a+i);}
			setx(e, s, c+i, x);
		}
		break;
	case OP_MUL_V:
		x = newx(e); lx(e, x, a); opx(e, 0xf3, 0x159, x, b);
		for (i = 1; i < 3; i++) {lx(e, 0, a+i); opx(e, 0xf3, 0x159, 0, b+i); RR(e,0xf3,0,0x158,x,0);}
		setx(e, s, c, x);
		break;
	case OP_EQ_F: case OP_NE_F: case OP_LT_F: case OP_GT_F: case OP_LE_F: case OP_GE_F:
		if (st->op == OP_LT_F || st->op == OP_LE_F) {r = a; a = b; b = r;}	//as b > a, b >= a
		if ((how = nextif(e, s, c)))
		{
			runcheck(e, s, s+1, s+1+st[1].b);
			x = rx(e, a); opx(e, 0, 0x12e, x, b);
			branch(e, s, how, st->op == OP_EQ_F?0x100:st->op == OP_NE_F?0x101:(st->op == OP_LT_F || st->op == OP_GT_F)?CC_A:CC_AE);
			*skip = 1;
			break;
		}
		if (st->op == OP_EQ_F || st->op == OP_NE_F) {lx(e, 0, a); opx(e, 0xf3, 0x1c2, 0, b); B(st->op == OP_EQ_F?0:4);}
		else {lx(e, 0, b); opx(e, 0xf3, 0x1c2, 0, a); B((st->op == OP_LT_F || st->op == OP_GT_F)?1:2);}
		r = newr(e); RR(e,0x66,0,0x17e,0,r); ALUI(e, 0, 4, r, ONEF); boolr(e, s, c, r);
		break;
	case OP_EQ_I: case OP_NE_I: case OP_LT_I: case OP_GT_I: case OP_LE_I: case OP_GE_I: case OP_EQ_E: case OP_NE_E: case OP_EQ_FNC: case OP_NE_FNC:
		switch(st->op)
		{
		case OP_EQ_I: case OP_EQ_E: case OP_EQ_FNC: q = CC_E; break;
		case OP_NE_I: case OP_NE_E: case OP_NE_FNC: q = CC_NE; break;
		case OP_LT_I: q = CC_L; break; case OP_GT_I: q = CC_G; break; case OP_LE_I: q = CC_LE; break; default: q = CC_GE; break;
		}
		how = nextif(e, s, c);
		if (how) runcheck(e, s, s+1, s+1+st[1].b);
		r = ri(e, a);
		if (isimm(e, b)) {if (!j->G[b]) RR(e,0,0,0x85,r,r); else ALUI(e, 0, 7, r, j->G[b]);} else opi(e, 0x3b, r, b);
		if (how) {branch(e, s, how, q); *skip = 1; break;}
		B(0x0f); B(0x90|q); B(0xc0); RR(e,0,0,0x1b6,AX,AX);
		if (st->op == OP_EQ_E || st->op == OP_NE_E || st->op == OP_EQ_FNC || st->op == OP_NE_FNC) {RR(e,0,0,0xf7,3,AX); ALUI(e, 0, 4, AX, ONEF);}
		r = newr(e); RR(e,0,0,0x8b,r,AX); setr(e, s, c, r);
		break;
	case OP_EQ_S: case OP_NE_S:
		how = nextif(e, s, c);
		if (how) runcheck(e, s, s+1, s+1+st[1].b);
		hcall(e, s, JP_STRCMP, a, b, 1);
		if (how) {RR(e,0,0,0x85,AX,AX); branch(e, s, how, st->op == OP_EQ_S?CC_E:CC_NE); *skip = 1; break;}
		if (st->op == OP_EQ_S) {ALUI(e, 0, 7, AX, 1); RR(e,0,0,0x19,AX,AX); ALUI(e, 0, 4, AX, ONEF); r = newr(e); RR(e,0,0,0x8b,r,AX); boolr(e, s, c, r);}
		else {x = newx(e); RR(e,0,0,0x157,x,x); RR(e,0xf3,0,0x12a,x,AX); setx(e, s, c, x);}
		break;
	case OP_AND_F: case OP_OR_F:
		how = nextif(e, s, c);
		if (how) runcheck(e, s, s+1, s+1+st[1].b);
		if (st->op == OP_OR_F)
		{	//(a|b) without the signs
			r = newr(e); li(e, r, a); opi(e, 0x0b, r, b); RR(e,0,0,0x01,r,r);
			if (how) {branch(e, s, how, CC_NE); *skip = 1; break;}
			RR(e,0,0,0xf7,3,r); RR(e,0,0,0x19,r,r); ALUI(e, 0, 4, r, ONEF); boolr(e, s, c, r);
			break;
		}
		r = newr(e); li(e, r, a); li(e, CX, b);
		RR(e,0,0,0x01,r,r); RR(e,0,0,0xf7,3,r); RR(e,0,0,0x19,r,r); RR(e,0,0,0x01,CX,CX); RR(e,0,0,0xf7,3,CX); RR(e,0,0,0x19,CX,CX); RR(e,0,0,0x21,CX,r);
		if (how) {branch(e, s, how, CC_NE); *skip = 1; break;}
		ALUI(e, 0, 4, r, ONEF); boolr(e, s, c, r);
		break;
	case OP_AND_I: case OP_OR_I:
		r = newr(e); li(e, r, a);
		if (st->op == OP_OR_I) opi(e, 0x0b, r, b);
		else {li(e, CX, b); RR(e,0,0,0xf7,3,r); RR(e,0,0,0x19,r,r); RR(e,0,0,0xf7,3,CX); RR(e,0,0,0x19,CX,CX); RR(e,0,0,0x21,CX,r);}
		RR(e,0,0,0xf7,3,r); RR(e,0,0,0x19,r,r); RR(e,0,0,0xf7,3,r); setr(e, s, c, r);
		break;
	case OP_NOT_F: case OP_NOT_ENT: case OP_NOT_I:
		how = nextif(e, s, c);
		if (how) runcheck(e, s, s+1, s+1+st[1].b);
		r = newr(e); li(e, r, a);
		if (st->op == OP_NOT_F) RR(e,0,0,0x01,r,r); else if (how) RR(e,0,0,0x85,r,r);
		if (how) {branch(e, s, how, CC_E); *skip = 1; break;}
		ALUI(e, 0, 7, r, 1); RR(e,0,0,0x19,r,r); ALUI(e, 0, 4, r, st->op == OP_NOT_I?1:ONEF); boolr(e, s, c, r);
		break;
	case OP_ADD_I: case OP_SUB_I: case OP_BITAND_I: case OP_BITOR_I: case OP_BITXOR_I: case OP_MUL_I:
		r = newr(e); li(e, r, a);
		q = st->op == OP_ADD_I?0x03:st->op == OP_SUB_I?0x2b:st->op == OP_BITAND_I?0x23:st->op == OP_BITOR_I?0x0b:st->op == OP_BITXOR_I?0x33:0x1af;
		opi(e, q, r, b); setr(e, s, c, r);
		break;
	case OP_ADD_PIW:
		if (isimm(e, b)) {r = newr(e); li(e, r, a); if (j->G[b]) ALUI(e, 0, 0, r, j->G[b]*4);}
		else {q = ri(e, b); r = newr(e); li(e, r, a); MX(e,0,0,0x8d,r,r,q,2,0);}
		setr(e, s, c, r);
		break;
	case OP_BITAND_F: case OP_BITOR_F:
		opx(e, 0xf3, 0x12c, AX, a); opx(e, 0xf3, 0x12c, CX, b); RR(e,0,0,st->op == OP_BITAND_F?0x23:0x0b,AX,CX);
		x = newx(e); RR(e,0,0,0x157,x,x); RR(e,0xf3,0,0x12a,x,AX); setx(e, s, c, x);
		break;
	case OP_CONV_ITOF:
		if ((q = fx(e, a)) >= 0 && e->x[q].dirty) ri(e, a);
		x = newx(e); RR(e,0,0,0x157,x,x); if ((r = fr(e, a)) >= 0) RR(e,0xf3,0,0x12a,x,r); else MG(0xf3,0x12a,x,a);
		setx(e, s, c, x);
		break;
	case OP_CONV_FTOI:
		if ((q = fr(e, a)) >= 0 && e->r[q].dirty) rx(e, a);
		r = newr(e);
		if ((x = fx(e, a)) >= 0) RR(e,0xf3,0,0x12c,r,x); else MG(0xf3,0x12c,r,a);
		setr(e, s, c, r);
		break;
	case OP_STORE_F: case OP_STORE_ENT: case OP_STORE_FLD: case OP_STORE_S: case OP_STORE_I: case OP_STORE_FNC: case OP_STORE_P:
		if (a == b) break;
		if (isimm(e, a) && !e->elide[s-e->first] && fr(e, a) < 0) {c_drop(e, b); MOVMI(e, b, j->G[a]); break;}
		if ((x = fx(e, a)) >= 0)
		{
			if (e->elide[s-e->first]) {q = newx(e); RR(e,0,0,0x128,q,x); setx(e, s, b, q);}
			else {c_drop(e, b); c_store(e, 1, x, b);}
			break;
		}
		r = fr(e, a);
		if (r >= 0 && !e->elide[s-e->first]) {c_drop(e, b); c_store(e, 0, r, b); break;}
		q = newr(e); li(e, q, a); setr(e, s, b, q);
		break;
	case OP_STORE_V: copy3(e, s, b, a, e->elide[s-e->first]); break;
	case OP_LOAD_F: case OP_LOAD_FLD: case OP_LOAD_ENT: case OP_LOAD_S: case OP_LOAD_FNC: case OP_LOAD_I: case OP_LOAD_P: case OP_LOAD_V:
		edict(e, s, a, 0); d = field(e, s, b, ac.wc, 0);
		if (ac.wc == 1) {r = newr(e); rcxmem(e, 0, 0x8b, r, d, 0); setr(e, s, c, r); break;}
		if (e->elide[s-e->first])
		{
			for (i = 0; i < 3; i++) {x = newx(e); rcxmem(e, 0xf3, 0x110, x, d, i); setx(e, s, c+i, x);}
			break;
		}
		rcxmem(e, 0xf3, 0x17e, 0, d, 0);	//(both read before either is written: no slot is a field)
		rcxmem(e, 0, 0x8b, AX, d, 2);
		for (i = 0; i < 3; i++) c_drop(e, c+i);
		MG(0x66,0x1d6,0,c); MG(0,0x89,AX,c+2);
		break;
	case OP_STOREF_F: case OP_STOREF_I: case OP_STOREF_S: case OP_STOREF_V:
		edict(e, s, a, 1); d = field(e, s, b, 1, 1);
		if (ac.rc == 1)
		{
			if ((x = fx(e, c)) >= 0) rcxmem(e, 0xf3, 0x111, x, d, 0);
			else if (isimm(e, c) && d >= 0) {rcxmem(e, 0, 0xc7, 0, d, 0); D4(e, j->G[c]);}
			else {r = ri(e, c); rcxmem(e, 0, 0x89, r, d, 0);}
		}
		else {for (i = 0; i < 3; i++) {lx(e, 0, c+i); rcxmem(e, 0xf3, 0x111, 0, d, i);}}
		r = ri(e, a); MB(e,0,1,0x8b,CX,R13,OF(entwritten)); MX(e,0,0,0xc6,0,CX,r,0,0); B(1);
		break;
	case OP_LOADP_F: case OP_LOADP_FLD: case OP_LOADP_ENT: case OP_LOADP_S: case OP_LOADP_FNC: case OP_LOADP_I: case OP_LOADP_V:
		ptr(e, s, a, b, ac.wc*4, 0);
		if (ac.wc == 1) {r = newr(e); MX(e,0,0,0x8b,r,R14,AX,0,0); setr(e, s, c, r); break;}
		for (i = 0; i < 3; i++) {x = newx(e); MX(e,0xf3,0,0x110,x,R14,AX,0,i*4); setx(e, s, c+i, x);}
		break;
	case OP_STOREP_F: case OP_STOREP_I: case OP_STOREP_ENT: case OP_STOREP_FLD: case OP_STOREP_S: case OP_STOREP_FNC: case OP_STOREP_V:
		ptr(e, s, b, c, ac.ra*4, 1);
		if (ac.ra == 1)
		{
			if ((x = fx(e, a)) >= 0) MX(e,0xf3,0,0x111,x,R14,AX,0,0);
			else {r = ri(e, a); MX(e,0,0,0x89,r,R14,AX,0,0);}
		}
		else {c_flush(e, a, 3); for (i = 0; i < 3; i++) {MG(0,0x8b,CX,a+i); MX(e,0,0,0x89,CX,R14,AX,0,i*4);}}
		c_alias(e);
		break;
	case OP_GLOBALADDRESS:
		i = (int)((char*)(j->G+a)-j->strings);
		r = newr(e);
		if (isimm(e, b)) MOVRI(e, r, i+j->G[b]*4);
		else {li(e, r, b); RR(e,0,0,0xc1,4,r); B(2); ALUI(e, 0, 0, r, i);}
		setr(e, s, c, r);
		break;
	case OP_LOADA_F: case OP_LOADA_I: case OP_LOADA_FLD: case OP_LOADA_ENT: case OP_LOADA_S: case OP_LOADA_FNC: case OP_LOADA_V:
		i = (int)(j->ps->globals_bytes>>2)-(ac.wc-1);
		li(e, AX, b); if (a) ALUI(e, 0, 0, AX, a);
		ALUI(e, 0, 7, AX, i); coldjump(e, CC_AE, s, 0);
		if (ac.wc == 1) {r = newr(e); MX(e,0,0,0x8b,r,BX,AX,2,0); setr(e, s, c, r); break;}
		for (i = 0; i < 3; i++) {x = newx(e); MX(e,0xf3,0,0x110,x,BX,AX,2,i*4); setx(e, s, c+i, x);}
		break;
	case OP_BOUNDCHECK:
		if (isimm(e, a)) {if ((unsigned)j->G[a] < (unsigned)c || (unsigned)j->G[a] >= (unsigned)b) {bailnow(e, s); c_clear(e); *live = 0;} break;}
		r = ri(e, a);
		if (c) {ALUI(e, 0, 7, r, c); coldjump(e, CC_B, s, 0);}
		ALUI(e, 0, 7, r, b); coldjump(e, CC_AE, s, 0);
		break;
	case OP_GOTO:
		if (s+a < e->first || s+a >= e->end) {bailnow(e, s); *live = 0; break;}
		runcheck(e, s, s, s+a); jumpto(e, -1, s+a); *live = 0;
		break;
	case OP_IF_I: case OP_IF_F: case OP_IFNOT_I: case OP_IFNOT_F:
		if (s+b < e->first || s+b >= e->end) {bailnow(e, s); c_clear(e); *live = 0; break;}
		how = st->op == OP_IF_I || st->op == OP_IF_F;
		i = e->flslot == a && e->flpos == e->p;
		if (s+b <= s) {i = 0; runcheck(e, s, s, s+b);}
		if (i) ;
		else if (st->op == OP_IF_F || st->op == OP_IFNOT_F) {li(e, AX, a); RR(e,0,0,0x01,AX,AX);}
		else if ((r = fr(e, a)) >= 0) RR(e,0,0,0x85,r,r);
		else if ((x = fx(e, a)) >= 0 && e->x[x].dirty) {r = ri(e, a); RR(e,0,0,0x85,r,r);}
		else {MG(0,0x83,7,a); B(0);}
		jumpto(e, how?CC_NE:CC_E, s+b);
		c_dropdirty(e);
		break;
	case OP_DONE: case OP_RETURN:
		copy3(e, s, 1, a, 0);
		c_clear(e);
		if (s+1 < e->end && !(s+2 == e->end && !e->lab[s+1-e->first])) jumpto(e, -1, e->end);	//(a last DONE nothing jumps to is not made)
		*live = 0;
		break;
	default:	//calls
		J64_Call(e, s, st, ac);
		break;
	}
}

//which writes can stay in a register: elide[], one a statement. exposed: instead marks the temporaries that are read before they are
//written, or after a call they were written before (SF_SHARED: always kept in memory)
static void J64_Liveness(struct jit64_s *j, const mfunction_t *f, int first, int n, const unsigned char *lead, unsigned char *elide, int exposed)
{
	int lo = f->parm_start, nl = f->locals, w, i, k, b, nb = 0, again, ntr = 0, *map = j->map; size_t z;
	unsigned long long *in, *live, *need, t; int *bs, *tr;
	const int not = SF_ADDR|SF_NAMED|SF_SHARED|SF_IMM;
#define ADDSLOT(slot,cnt) for (k = 0; k < (cnt); k++) {int q = (slot)+k; if ((unsigned)q < (unsigned)j->ng && map[q] < 0 && !(j->flag[q]&not) && (q >= j->tmp || (!exposed && (unsigned)(q-lo) < (unsigned)nl))) {map[q] = ntr; tr[ntr++] = q;}}
#define EACH(slot,cnt) for (k = 0; k < (cnt); k++) if ((unsigned)((slot)+k) < (unsigned)j->ng && (i2 = map[(slot)+k]) >= 0)
	bs = malloc((n+1)*sizeof(int)*2+(size_t)n*9*sizeof(int)); tr = bs+(n+1)*2;
	for (i = 0; i < n; i++)
	{
		const dstatement32_t *st = j->st+first+i; j64acc_t ac = J64_Acc(st->op);
		if (!i || lead[i]) {bs[n+1+i] = nb; bs[nb++] = i;}
		ADDSLOT(st->a, ac.ra); ADDSLOT(st->b, ac.rb|ac.wb); ADDSLOT(st->c, ac.rc|ac.wc);
	}
	if (!ntr) {free(bs); return;}
	w = (ntr+63)>>6; bs[nb] = n; z = (size_t)w*8;
	in = calloc(nb+3, z); live = in+(size_t)nb*w; need = live+w;
	for (again = 2; again; again--)
	{
		int ch = 0, last = again == 1;
		for (b = nb-1; b >= 0; b--)
		{
			const dstatement32_t *st = j->st+first+bs[b+1]-1; j64acc_t ac = J64_Acc(st->op); int to = -1, fall = 1, i2, jump = ac.kind == K_GOTO || ac.kind == K_IF;
			memset(live, 0, z);
			if (ac.kind == K_GOTO) {to = bs[b+1]-1+(int)st->a; fall = 0;} else if (ac.kind == K_IF) to = bs[b+1]-1+(int)st->b; else if (ac.kind == K_RET) fall = 0;
			if (jump && to >= 0 && to < n) for (i = 0; i < w; i++) live[i] |= in[(size_t)bs[n+1+to]*w+i];
			else if (jump) memset(live, 0xff, z);
			if (fall && b+1 < nb) for (i = 0; i < w; i++) live[i] |= in[(size_t)(b+1)*w+i];
			else if (fall) memset(live, 0xff, z);
			memcpy(need, live, z);
			for (i = bs[b+1]-1; i >= bs[b]; i--)
			{
				int ws, wn;
				st = j->st+first+i; ac = J64_Acc(st->op);
				if (ac.kind == K_UNK) {memset(live, 0xff, z); memset(need, 0xff, z); continue;}
				if (ac.kind == K_CALL)
				{
					if (last && exposed) for (k = 0; k < ntr; k++) if (live[k>>6]>>(k&63)&1) j->flag[tr[k]] |= SF_SHARED;
					for (k = 0; k < w; k++) need[k] |= live[k];
				}
				if (exposed && (ac.kind == K_CALL || ac.kind == K_RET))
				{	//three words are copied of a one-word value too: those beside it are nobody's
					if (ac.rb) ac.rb = 1;
					if (ac.rc) ac.rc = 1;
					ac.ra = 1;
				}
				ws = ac.wb?st->b:st->c; wn = ac.wb?ac.wb:ac.wc;
				if (last && !exposed && wn && ac.kind == K_ALU)
				{
					int ok = 0;
					EACH(ws, wn) {t = need[i2>>6]>>(i2&63); ok += !(t&1);}
					elide[i] = ok == wn;
					if (ntr) j->nst++, j->nel += elide[i];
				}
				EACH(ws, wn) {t = ~(1ull<<(i2&63)); live[i2>>6] &= t; need[i2>>6] &= t;}
				EACH(st->a, ac.ra) live[i2>>6] |= 1ull<<(i2&63);
				EACH(st->b, ac.rb) live[i2>>6] |= 1ull<<(i2&63);
				EACH(st->c, ac.rc) live[i2>>6] |= 1ull<<(i2&63);
			}
			if (memcmp(in+(size_t)b*w, live, z)) {memcpy(in+(size_t)b*w, live, z); ch = 1;}
		}
		if (ch && !last) again++;	//until nothing changes, then once more to mark
	}
	if (exposed) for (k = 0; k < ntr; k++) if (in[k>>6]>>(k&63)&1) j->flag[tr[k]] |= SF_SHARED;
	for (k = 0; k < ntr; k++) map[tr[k]] = -1;
	free(in); free(bs);
#undef EACH
#undef ADDSLOT
}
static void J64_Leaders(struct jit64_s *j, int first, int n, unsigned char *lead, unsigned char *lab)
{
	int i;
	for (i = 0; i < n; i++)
	{
		const dstatement32_t *st = j->st+first+i; j64acc_t ac = J64_Acc(st->op); int to = ac.kind == K_GOTO?i+(int)st->a:ac.kind == K_IF?i+(int)st->b:-1;
		if (to >= 0 && to < n) {lead[to] = 1; if (lab) lab[to] = 1;}
		if (ac.kind == K_GOTO || ac.kind == K_IF || ac.kind == K_RET) lead[i+1] = 1;
	}
}

static int J64_Protect(struct jit64_s *j, unsigned from, unsigned to, int write)
{
	size_t a = (size_t)(j->code+from)&~(size_t)4095, b = ((size_t)(j->code+to)+4095)&~(size_t)4095;
#ifdef _WIN32
	DWORD o; return VirtualProtect((void*)a, b-a, write?PAGE_READWRITE:PAGE_EXECUTE_READ, &o);
#else
	return !mprotect((void*)a, b-a, write?PROT_READ|PROT_WRITE:PROT_READ|PROT_EXEC);
#endif
}

static double J64_Now(void) {
#ifdef _WIN32
	LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f); return (double)c.QuadPart/f.QuadPart;
#else
	struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec+t.tv_nsec*1e-9;
#endif
}
static int J64_CompileFn(struct jit64_s *j, int k);
static int J64_Compile(struct jit64_s *j, int k)
{
	double t = J64_Now(); int r = J64_CompileFn(j, k);
	t = J64_Now()-t; j->tcomp += t; if (t > j->tmax) {j->tmax = t; j->kmax = k;}
	return r;
}
static int J64_CompileFn(struct jit64_s *j, int k)
{
	progfuncs_t *progfuncs = j->pf; em_t em, *e = &em; const mfunction_t *f = j->ps->functions+k; int n, i, s, live, skip, c, np; unsigned char *lead, *mem;
	unsigned hot0 = (j->hot+15)&~15u, cold0 = j->cold, codeend; j64cont_t *ct; j64fn_t *fn = j->fn+k; size_t need, coldneed = 0;
	if (f->first_statement <= 0 || j->fend[k] <= f->first_statement) return 0;
	n = j->fend[k]-f->first_statement; need = (size_t)n*240+4096;
	if (hot0+need > j->hotend) return 0;
	memset(e, 0, sizeof(*e)); e->j = j; e->k = k; e->f = f; e->first = f->first_statement; e->end = e->first+n;
	mem = malloc((size_t)n*(3+8+4*sizeof(j64cold_t)+2*sizeof(*e->fix)+sizeof(j64cont_t))+4096);
	ct = (j64cont_t*)mem; e->cold = (j64cold_t*)(ct+n+2); e->fix = (void*)(e->cold+(size_t)n*4+4); e->old = (unsigned*)(e->fix+n*2+4)+1; e->ofs = e->old+n+2; lead = (unsigned char*)(e->ofs+n+2); e->lab = lead+n+1; e->elide = e->lab+n+1;
	memset(lead, 0, (size_t)n+1); memset(e->lab, 0, (size_t)n+1);
	J64_Leaders(j, e->first, n, lead, e->lab);
	memset(e->elide, 0, (size_t)n+1); J64_Liveness(j, f, e->first, n, lead, e->elide, 0);
	J64_Protect(j, hot0, hot0+need, 1);
	e->base = j->code; np = 0;
	for (e->pass = 0; e->pass < 2; e->pass++)
	{
		int cn = 0; unsigned entry, body;
		e->p = e->base+hot0; e->ncold = e->nfix = 0; memset(e->ofs, 0xff, ((size_t)n+1)*4); c_clear(e);
		//entered with a native call: edx = the caller's statement
		entry = e->p-e->base;
		c = f->locals;
		MB(e,0,0,0x8f,0,BP,FR(ret));
		ALUMI(e, 7, R13, OI(pr_depth), MAX_STACK_DEPTH); {int q = j->bailp; B(0x0f); B(0x80|CC_AE); D4(e, q-(int)(e->p+4-e->base));}
		MB(e,0,0,0x89,DX,BP,FR(s)); MB(e,0,1,0x8b,AX,R13,OI(pr_xfunction)); MB(e,0,1,0x89,AX,BP,FR(f));
		RR(e,0,0,0x31,AX,AX); MB(e,0x66,0,0x89,AX,BP,FR(stepping)); MB(e,0,0,0x89,AX,BP,FR(pushed));
		ALUI(e, 1, 0, BP, sizeof(prstack_t)); MB(e,0,0,0xff,0,R13,OI(pr_depth));
		if (c > 0) {cpy(e, R15, 0, BX, f->parm_start*4, c); ALUI(e, 1, 0, R15, c*4); ALUMI(e, 0, R13, OI(localstack_used), c);}
		B(0x48); B(0xb8); {const void *q = f; memcpy(e->p, &q, 8); e->p += 8;} MB(e,0,1,0x89,AX,R13,OI(pr_xfunction));
		for (i = 0, np = f->parm_start; i < f->numparms; i++)
		{
			int z = f->parm_size[i], q;
			for (q = 0; q < z; q++, np++) {MG(0,0x8b,AX,4+i*3+q); MG(0,0x89,AX,np);}
		}
		body = e->p-e->base;
		for (s = e->first, live = 1, skip = 0; s < e->end; s++)
		{
			if (skip) {skip = 0; e->ofs[s-e->first] = e->p-e->base; continue;}
			if (e->lab[s-e->first]) {c_clear(e); live = 1;}
			e->ofs[s-e->first] = e->p-e->base; e->old[-1] = e->pass?e->old[s-e->first]:0;
			if (!live) continue;
			J64_Statement(e, s, &live, &skip);
			if (J64_Acc(j->st[s].op).kind == K_CALL) {ct[cn].s = s+1; ct[cn++].ofs = e->p-e->base; live = 1;}
		}
		if (live) bailnow(e, e->end);
		//the way out
		e->ofs[n] = e->p-e->base; c_clear(e); e->old[-1] = e->pass?e->old[n]:0;
		MB(e,0,1,0x83,7,BP,FR(ret)-(int)sizeof(prstack_t)); B(0); B(0x0f); B(0x80|CC_E); D4(e, (int)j->leavep-(int)(e->p+4-e->base));
		ALUI(e, 1, 5, BP, sizeof(prstack_t)); MB(e,0,0,0xff,1,R13,OI(pr_depth));
		if (c > 0) {ALUI(e, 1, 5, R15, c*4); ALUMI(e, 5, R13, OI(localstack_used), c); cpy(e, BX, f->parm_start*4, R15, 0, c);}
		MB(e,0,1,0x8b,AX,BP,FR(f)); MB(e,0,1,0x89,AX,R13,OI(pr_xfunction));
		MB(e,0,0,0xff,6,BP,FR(ret)); B(0xc3);
		codeend = e->p-e->base;
		if (!e->pass)
		{
			memcpy(e->old, e->ofs, ((size_t)n+1)*4); coldneed = (size_t)e->ncold*(32+9*(NIR+14));
			if (cold0+coldneed > j->coldend) {J64_Protect(j, hot0, hot0+need, 0); free(mem); return 0;}
			J64_Protect(j, cold0, cold0+coldneed, 1);
			continue;
		}
		for (i = 0; i < e->nfix; i++)
		{
			unsigned at = e->fix[i].at, to = e->ofs[e->fix[i].to]; int d;
			if (e->fix[i].small) {d = (int)(to-at-1); if (d < -128 || d > 127) {fprintf(stderr, "J64: branch out of reach in function %i\n", k); abort();} e->base[at] = (unsigned char)d;}
			else {d = (int)(to-at-4); memcpy(e->base+at, &d, 4);}
		}
		//early ways out, away from the rest
		e->p = e->base+cold0;
		for (i = 0; i < e->ncold; i++)
		{
			j64cold_t *q = e->cold+i; int d = (int)((unsigned)(e->p-e->base)-q->at-4), m;
			memcpy(e->base+q->at, &d, 4);
			for (m = 0; m < q->n; m++) c_store(e, q->d[m].x, q->d[m].r, q->d[m].slot);
			if (q->run) {MB(e,0,0,0xc7,0,SP,32); D4(e, 1);}
			MOVRI(e, DX, q->s); JMPP(e, 0xe9, j->bailp);
		}
		j->hot = codeend; j->cold = e->p-e->base;
		fn->cont = malloc((cn+1)*sizeof(*ct)); memcpy(fn->cont, ct, cn*sizeof(*ct)); fn->ncont = cn; fn->entry = entry; fn->body = body;
	}
	J64_Protect(j, hot0, hot0+need, 0); J64_Protect(j, cold0, cold0+coldneed, 0);
	j->tab[k] = j->code+fn->entry; j->ncomp++;
	free(mem);
	(void)progfuncs;
	return 1;
}
static void *J64_Lazy(progfuncs_t *progfuncs, int k)	//from the machine code: where function k starts
{
	struct jit64_s *j = prinst.jit64;
	if (!j->fn[k].entry && !J64_Compile(j, k)) return j->code+j->lazyfail;	//edx is the call's statement: the interpreter does it (its return address is dropped with the stack)
	return j->code+j->fn[k].entry;
}

static void J64_Stubs(struct jit64_s *j)
{
	progfuncs_t *progfuncs = j->pf; em_t em, *e = &em; int i; unsigned exitp, out; static const unsigned char sv[] = {BX,BP,SI,DI,R12,R13,R14,R15}; unsigned char *q;
#ifdef _WIN32
	const int A1 = CX, A2 = DX, XS = 160;
#else
	const int A1 = DI, A2 = SI, XS = 0;
#endif
	memset(e, 0, sizeof(*e)); e->j = j; e->base = j->code; e->p = j->code+16;
	//int enter(void *target, j64ctx_t *c)
	j->enter = (void*)e->p;
	for (i = 0; i < 8; i++) {if (sv[i]&8) B(0x41); B(0x50|(sv[i]&7));}
	ALUI(e, 1, 5, SP, 56+XS);
#ifdef _WIN32
	for (i = 6; i < 16; i++) MB(e,0,0,0x111,i,SP,48+(i-6)*16);
#endif
	MB(e,0,1,0x89,A2,SP,40); RR(e,0,1,0x8b,AX,A1); RR(e,0,1,0x8b,R11,A2);
	MB(e,0,0,0x8b,CX,R11,offsetof(j64ctx_t,runaway)); MB(e,0,0,0x89,CX,SP,32);
	MB(e,0,1,0x8b,BX,R11,offsetof(j64ctx_t,G)); MB(e,0,1,0x8b,BP,R11,offsetof(j64ctx_t,frame)); MB(e,0,1,0x8b,R13,R11,offsetof(j64ctx_t,anchor));
	MB(e,0,1,0x8b,R14,R11,offsetof(j64ctx_t,strings)); MB(e,0,1,0x8b,R15,R11,offsetof(j64ctx_t,locals)); MB(e,0,1,0x8b,R12,R11,offsetof(j64ctx_t,numed));
	RR(e,0,0,0xff,4,AX);
	//eax = why, edx = statement
	exitp = e->p-e->base;
	MB(e,0,1,0x8b,CX,SP,40); MB(e,0,0,0x89,AX,CX,offsetof(j64ctx_t,act)); MB(e,0,0,0x8b,AX,SP,32); MB(e,0,0,0x89,AX,CX,offsetof(j64ctx_t,runaway));
#ifdef _WIN32
	for (i = 6; i < 16; i++) MB(e,0,0,0x110,i,SP,48+(i-6)*16);
#endif
	RR(e,0,0,0x8b,AX,DX); ALUI(e, 1, 0, SP, 56+XS);
	for (i = 7; i >= 0; i--) {if (sv[i]&8) B(0x41); B(0x58|(sv[i]&7));}
	B(0xc3);
	j->bailp = e->p-e->base; MOVRI(e, AX, J64_BAIL); JMPP(e, 0xe9, exitp);
	j->lazyfail = e->p-e->base; ALUI(e, 1, 0, SP, 8); JMPP(e, 0xe9, j->bailp);
	j->leavep = e->p-e->base; MOVRI(e, AX, J64_LEAVE); JMPP(e, 0xe9, exitp);
	out = e->p-e->base; ALUI(e, 1, 0, SP, 8); MOVRI(e, AX, J64_RESUME); JMPP(e, 0xe9, exitp);
	for (i = 0; i < 9; i++)
	{	//a builtin: edx = statement, ecx = its number
		while ((size_t)e->p&15) B(0xcc);
		j->bst[i] = e->p-e->base;
		MB(e,0,0,0x89,DX,R13,OI(pr_xstatement)); MB(e,0,0,0x89,DX,SP,8+36);
		MB(e,0,0,0xc7,0,R13,OF(callargc)); D4(e, i); MB(e,0,0,0xc7,0,R13,OF(callprogs)); D4(e, 0);
		ALUI(e, 1, 5, SP, 40);
		RIP(e, 1, 0x8b, AX, &j->pool[JP_BUILTINS]); MX(e,0,1,0x8b,AX,AX,CX,3,0);
		RR(e,0,1,0x8b,A2,BX); MB(e,0,1,0x8d,A1,R13,-(int)J64_ANCH);
		RR(e,0,0,0xff,2,AX);
		ALUI(e, 1, 0, SP, 40);
		MB(e,0,0,0x8b,DX,SP,8+36); MB(e,0,0,0x3b,DX,R13,OI(pr_xstatement)); B(0x0f); B(0x80|CC_NE); D4(e, (int)out-(int)(e->p+4-e->base));
		MB(e,0,0,0x8b,AX,R13,OF(debug_trace)); MB(e,0,0,0x0b,AX,R13,OI(profiling)); MB(e,0,0,0x0b,AX,R13,OI(pr_typecurrent)); MB(e,0,0,0x0b,AX,R13,OF(callprogs));
		MB(e,0,1,0x0b,AX,R13,OI(watch_ptr)); B(0x75); q = e->p; B(0); B(0xc3); *q = e->p-q-1; JMPP(e, 0xe9, out);
	}
	//the first call of a function: edx = statement, ecx = function
	j->lazyp = e->p-e->base;
	MB(e,0,0,0x89,DX,SP,8+36); ALUI(e, 1, 5, SP, 40);
#ifdef _WIN32
	RR(e,0,0,0x8b,DX,CX);
#else
	RR(e,0,0,0x8b,SI,CX);
#endif
	MB(e,0,1,0x8d,A1,R13,-(int)J64_ANCH); RIP(e, 0, 0xff, 2, &j->pool[JP_LAZY]);
	ALUI(e, 1, 0, SP, 40); MB(e,0,0,0x8b,DX,SP,8+36); RR(e,0,0,0xff,4,AX);
	j->hot = e->p-e->base;
	(void)progfuncs;
}

//what lies between C's frames on the stack. Windows walks it for a longjmp out of a builtin, both systems for a crash report
static void J64_Unwind(struct jit64_s *j, int on)
{
#ifdef _WIN32
	static const unsigned char sv[] = {R15,R14,R13,R12,DI,SI,BP,BX};
	RUNTIME_FUNCTION *t = (RUNTIME_FUNCTION*)(j->tab+j->nf+1); unsigned char *u; unsigned short *c; int k, i, extra; unsigned at = j->code-j->mem;
	if (!on) {if (j->unwind) RtlDeleteFunctionTable(t); j->unwind = 0; return;}
	for (k = 0; k < 3; k++)
	{	//entering and leaving, the ways to C (48 bytes deeper: the return address and their own frame), the functions
		u = (unsigned char*)(t+3)+k*80; extra = k == 1?48:0;
		t[k].BeginAddress = at+(k == 0?0:k == 1?j->bst[0]:j->hot); t[k].EndAddress = at+(k == 0?j->bst[0]:k == 1?j->hot:j->coldend); t[k].UnwindData = u-j->mem;
		u[0] = 1; u[1] = 0; u[3] = 0; c = (unsigned short*)(u+4);
#define UC(op,info) (*c++ = (unsigned short)(((info)<<4|(op))<<8))
		for (i = 15; i >= 6; i--) {UC(8, i); *c++ = (48+extra)/16+i-6;}
		UC(1, 0); *c++ = (56+160+extra)/8;
		for (i = 0; i < 8; i++) UC(0, sv[i]);
#undef UC
		u[2] = c-(unsigned short*)(u+4);
	}
	j->unwind = RtlAddFunctionTable(t, 3, (DWORD64)(size_t)j->mem);
#elif defined(__linux__)
	//as an .eh_frame, for the crash handler's backtrace(): without one it ends at the first of these frames. In the libgcc_s that glibc
	//itself opens for it; where there is none, there is no backtrace either.
	static void (*reg)(void*), (*dereg)(void*); static int tried; unsigned char *b = (unsigned char*)(j->tab+j->nf+1), *p = b, *q; int k;
	static const unsigned char cie[] = {20,0,0,0, 0,0,0,0, 1, 0, 1, 0x78, 16, 0x0c,7,8, 0x90,1, 0,0,0,0,0,0};	//CFA = rsp+8, the return address there
	static const unsigned char ofs[] = {0x83,2, 0x86,3, 0x8c,6, 0x8d,7, 0x8e,8, 0x8f,9};	//rbx, rbp, r12 to r15, where J64_Stubs pushes them
	if (!tried)
	{
		void *h = dlopen("libgcc_s.so.1", RTLD_NOW|RTLD_LOCAL); tried = 1;
		if (h) {reg = (void(*)(void*))dlsym(h, "__register_frame"); dereg = (void(*)(void*))dlsym(h, "__deregister_frame");}
	}
	if (!reg || !dereg) return;
	if (!on) {if (j->unwind) dereg(b); j->unwind = 0; return;}
	memcpy(p, cie, sizeof(cie)); p += sizeof(cie);
	for (k = 0; k < 2; k++)
	{	//the ways to C, 48 bytes deeper; the functions
		size_t from = (size_t)j->code+(k?j->hot:j->bst[0]), len = k?j->coldend-j->hot:j->hot-j->bst[0]; int cfa = k?128:176, n;
		q = p; p += 4; n = p-b; memcpy(p, &n, 4); p += 4; memcpy(p, &from, 8); p += 8; memcpy(p, &len, 8); p += 8;
		*p++ = 0x0e; *p++ = (cfa&127)|128; *p++ = cfa>>7; memcpy(p, ofs, sizeof(ofs)); p += sizeof(ofs);
		while ((p-q)&7) *p++ = 0;
		n = p-q-4; memcpy(q, &n, 4);
	}
	memset(p, 0, 4);
	reg(b); j->unwind = 1;
#endif
}
static void J64_Free(struct jit64_s *j)
{
	int i;
	if (!j) return;
	J64_Unwind(j, 0);
	for (i = 0; i < j->nf; i++) free(j->fn[i].cont);
	free(j->fn); free(j->fend); free(j->flag); free(j->map);
	if (j->mem)
#ifdef _WIN32
		VirtualFree(j->mem, 0, MEM_RELEASE);
#else
		munmap(j->mem, j->memsize);
#endif
	free(j);
}

static int J64_CmpInt(const void *a, const void *b) {return *(const int*)a-*(const int*)b;}
//what every word of the globals is (flag, tmp), and where the functions end
static void J64_Analyse(struct jit64_s *j)
{
	progfuncs_t *progfuncs = j->pf; progstate_t *ps = j->ps; int i, k, ns = j->ns, nf = j->nf, ng = j->ng, last = 0, *st = malloc((nf+1)*sizeof(int)), *own, n; unsigned char *lead;
	for (i = n = 0; i < nf; i++) if (ps->functions[i].first_statement > 0) st[n++] = ps->functions[i].first_statement;
	st[n] = ns; qsort(st, n, sizeof(int), J64_CmpInt);
	for (i = 0; i < nf; i++)
	{	//where the next function starts
		int lo = 0, hi = n, v = ps->functions[i].first_statement;
		while (lo < hi) {int m = (lo+hi)/2; if (st[m] <= v) lo = m+1; else hi = m;}
		j->fend[i] = v > 0?st[lo]:0;
	}
	for (i = 0; i < ns; i++)
	{
		const dstatement32_t *t = j->st+i; j64acc_t ac = J64_Acc(t->op); int w = ac.wb?t->b:t->c, wn = ac.wb?ac.wb:ac.wc;
		if (ac.kind == K_UNK && t->op != OP_SWITCH_F && t->op != OP_CASE && t->op != OP_CASERANGE) for (k = 0; k < 4; k++) {if ((unsigned)(t->b+k) < (unsigned)ng) j->flag[t->b+k] |= SF_WRITTEN; if ((unsigned)(t->c+k) < (unsigned)ng) j->flag[t->c+k] |= SF_WRITTEN;}
		for (k = 0; k < wn; k++) j->flag[w+k] |= SF_WRITTEN;
		if (t->op == OP_GLOBALADDRESS || (t->op >= OP_LOADA_F && t->op <= OP_LOADA_I)) j->flag[t->a] |= SF_ADDR|16;	//16: spread below
	}
	for (i = 0; i < 28; i++) j->flag[i] |= SF_WRITTEN;
	for (i = 0; i < nf; i++) if (ps->functions[i].first_statement > 0)
	{	//a call writes the parameters
		int p, z, o = ps->functions[i].parm_start;
		for (p = 0; p < ps->functions[i].numparms; p++) for (z = 0; z < ps->functions[i].parm_size[p]; z++, o++) if ((unsigned)o < (unsigned)ng) j->flag[o] |= SF_WRITTEN;
	}
	for (i = 0; i < nf; i++)
	{	//an array among a function's own slots: from its start to the end of them
		int lo = ps->functions[i].parm_start, hi = lo+ps->functions[i].locals, on = 0;
		if (ps->functions[i].first_statement <= 0) continue;
		for (k = lo; k < hi && k < ng; k++) {if (j->flag[k]&16) on = 1; if (on) j->flag[k] |= SF_ADDR;}
	}
	//the temporaries: behind the last variable, unless an array starts there (its elements have no names)
	for (i = 1, k = 28; i < ps->progs->numglobaldefs; i++)
	{
		ddef32_t *d = pr_globaldefs32+i; int z = d->ofs+((d->type&~(DEF_SHARED|DEF_SAVEGLOBAL)) == ev_vector?3:1);
		if (z > k) {k = z; last = d->ofs;}
	}
	j->tmp = (last && !(j->flag[last]&SF_ADDR))?k:ng;
	for (i = j->tmp; i < ng; i++) if (j->flag[i]&SF_ADDR) j->tmp = i+1;	//whatever this is: not one
	own = calloc(ng+16, sizeof(int));
	for (i = 0; i < nf; i++) if (ps->functions[i].first_statement > 0) for (k = ps->functions[i].parm_start; k < ps->functions[i].parm_start+ps->functions[i].locals && k < ng; k++) {if (own[k] && k < j->tmp) j->flag[k] |= SF_SHARED; own[k] = i+1;}
	for (i = 0; i < nf; i++)
	{
		int s, lo = ps->functions[i].parm_start, nl = ps->functions[i].locals;
		if (ps->functions[i].first_statement <= 0) continue;
		for (s = ps->functions[i].first_statement; s < j->fend[i]; s++)
		{
			const dstatement32_t *t = j->st+s; j64acc_t ac = J64_Acc(t->op);
#define RD(slot,cnt) for (k = 0; k < (cnt); k++) if ((unsigned)((slot)+k-lo) >= (unsigned)nl && (unsigned)((slot)+k) < (unsigned)j->tmp && own[(slot)+k]) j->flag[(slot)+k] |= SF_SHARED
			if (ac.kind == K_UNK) ac.ra = ac.rb = ac.rc = 4;
			RD(t->a, ac.ra); RD(t->b, ac.rb); RD(t->c, ac.rc);
#undef RD
		}
	}
	free(own);
	for (i = 1; i < ps->progs->numglobaldefs; i++)
	{
		ddef32_t *d = pr_globaldefs32+i; int ty = d->type&~(DEF_SHARED|DEF_SAVEGLOBAL);
		if ((unsigned)d->ofs+3 >= (unsigned)ng) continue;
		if (*PR_StringToNative(&progfuncs->funcs, d->s_name)) for (k = 0; k < (ty == ev_vector?3:1); k++) j->flag[d->ofs+k] |= SF_NAMED;
		if (j->flag[d->ofs]&(SF_WRITTEN|SF_ADDR)) continue;
		if (ty == ev_function && j->G[d->ofs] > 0 && j->G[d->ofs] < nf && !strcmp(PR_StringToNative(&progfuncs->funcs, d->s_name), PR_StringToNative(&progfuncs->funcs, ps->functions[j->G[d->ofs]].s_name))) j->flag[d->ofs] |= SF_FNC;
		if (ty == ev_field) j->flag[d->ofs] |= SF_IMM;
		else if (!strcmp(PR_StringToNative(&progfuncs->funcs, d->s_name), "IMMEDIATE")) for (k = 0; k < (ty == ev_vector?3:1); k++) if (!(j->flag[d->ofs+k]&(SF_WRITTEN|SF_ADDR))) j->flag[d->ofs+k] |= SF_IMM;
	}
	lead = malloc(ns+2);
	for (i = 0; i < nf; i++) if (ps->functions[i].first_statement > 0 && j->fend[i] > ps->functions[i].first_statement)
	{
		n = j->fend[i]-ps->functions[i].first_statement; memset(lead, 0, n+1);
		J64_Leaders(j, ps->functions[i].first_statement, n, lead, NULL); J64_Liveness(j, ps->functions+i, ps->functions[i].first_statement, n, lead, NULL, 1);
	}
	free(lead);
	free(st);
}

/*FTESurf Patch 2943: J64_Analyse's answer, kept for the next map: it took 35 ms of every load, and nearly always the same csprogs comes again.
All it read is compared byte for byte, never by a checksum: a server can send its own, made to look like another.*/
static struct
{
	int ns, nf, nd, ng, tmp, lo, len, nfnc, *fk, *fend, *fnc;	//fk: FKN words a function; lo, len: the names' part of the string table
	dstatement32_t *st; ddef32_t *defs; char *names; unsigned char *flag;
} j64kept;
#define FKN 7
static int *J64_FnKey(const progstate_t *ps, int nf)
{
	int i, *k = malloc((size_t)(nf+1)*FKN*sizeof(int)), *o = k;
	if (k) for (i = 0; i < nf; i++, o += FKN)
	{
		const mfunction_t *f = ps->functions+i;
		o[0] = f->first_statement; o[1] = f->parm_start; o[2] = f->locals; o[3] = f->numparms; o[4] = f->s_name; memcpy(o+5, f->parm_size, 8);
	}
	return k;
}
//where the names of functions and globals lie, 0 when one is not in the string table proper
static int J64_Names(progfuncs_t *progfuncs, const progstate_t *ps, int nf, int nd, int *lo, int *len)
{
	const ddef32_t *defs = ps->globaldefs32; unsigned a = ~0u, b = 0, v, z = (unsigned)prinst.addressableused; int i;
	for (i = 0; i < nf+nd; i++)
	{
		v = i < nf?ps->functions[i].s_name:defs[i-nf].s_name;
		if ((v & STRING_SPECMASK) == STRING_STATIC || (v & STRING_SPECMASK) == STRING_TEMP || v >= z) return 0;
		if (v < a) a = v;
		if (v > b) b = v;
	}
	if (a > b) return 0;
	*lo = a; *len = b-a+strlen(progfuncs->funcs.stringtable+b)+1;
	return 1;
}
static void J64_Forget(void)
{
	free(j64kept.fk); free(j64kept.fend); free(j64kept.fnc); free(j64kept.st); free(j64kept.defs); free(j64kept.names); free(j64kept.flag);
	memset(&j64kept, 0, sizeof(j64kept));
}
static int J64_Recall(struct jit64_s *j)
{
	int lo, len, i, nd = j->ps->progs->numglobaldefs, *fk, ok;
	if (!j64kept.flag || j64kept.ns != j->ns || j64kept.nf != j->nf || j64kept.nd != nd || j64kept.ng != j->ng || !J64_Names(j->pf, j->ps, j->nf, nd, &lo, &len) || lo != j64kept.lo || len != j64kept.len) return 0;
	for (i = 0; i < j64kept.nfnc; i++) if (j->G[j64kept.fnc[i*2]] != j64kept.fnc[i*2+1]) return 0;
	if (!(fk = J64_FnKey(j->ps, j->nf))) return 0;
	ok = !memcmp(fk, j64kept.fk, (size_t)j->nf*FKN*sizeof(int)); free(fk);
	if (!ok || memcmp(j->strings+lo, j64kept.names, len) || memcmp(j->ps->globaldefs32, j64kept.defs, (size_t)nd*sizeof(ddef32_t)) || memcmp(j->st, j64kept.st, (size_t)j->ns*sizeof(*j->st))) return 0;
	memcpy(j->flag, j64kept.flag, j->ng+16); memcpy(j->fend, j64kept.fend, j->nf*sizeof(int)); j->tmp = j64kept.tmp;
	return 1;
}
static void J64_Remember(struct jit64_s *j)
{
	int i, n, lo, len, nd = j->ps->progs->numglobaldefs;
	J64_Forget();
	if (!J64_Names(j->pf, j->ps, j->nf, nd, &lo, &len)) return;
	for (i = n = 0; i < j->ng; i++) n += !!(j->flag[i]&SF_FNC);
	j64kept.fk = J64_FnKey(j->ps, j->nf); j64kept.fend = malloc((j->nf+1)*sizeof(int)); j64kept.fnc = malloc((n+1)*2*sizeof(int)); j64kept.st = malloc((size_t)(j->ns+1)*sizeof(*j->st));
	j64kept.defs = malloc((size_t)(nd+1)*sizeof(ddef32_t)); j64kept.names = malloc(len); j64kept.flag = malloc(j->ng+16);
	if (!j64kept.fk || !j64kept.fend || !j64kept.fnc || !j64kept.st || !j64kept.defs || !j64kept.names || !j64kept.flag) {J64_Forget(); return;}
	for (i = 0; i < j->ng; i++) if (j->flag[i]&SF_FNC) {j64kept.fnc[j64kept.nfnc*2] = i; j64kept.fnc[j64kept.nfnc*2+1] = j->G[i]; j64kept.nfnc++;}
	memcpy(j64kept.fend, j->fend, j->nf*sizeof(int)); memcpy(j64kept.st, j->st, (size_t)j->ns*sizeof(*j->st)); memcpy(j64kept.defs, j->ps->globaldefs32, (size_t)nd*sizeof(ddef32_t));
	memcpy(j64kept.names, j->strings+lo, len); memcpy(j64kept.flag, j->flag, j->ng+16);
	j64kept.ns = j->ns; j64kept.nf = j->nf; j64kept.nd = nd; j64kept.ng = j->ng; j64kept.tmp = j->tmp; j64kept.lo = lo; j64kept.len = len;
}

static struct jit64_s *J64_New(progfuncs_t *progfuncs)
{
	struct jit64_s *j; progstate_t *ps = current_progstate; int i, ns = ps->progs->numstatements, nf = ps->progs->numfunctions, ng = ps->globals_bytes>>2, ml = 0; size_t data; double t = J64_Now();
	if (ps->structtype != PST_FTE32 || prinst.pr_typecurrent != 0 || progfuncs->funcs.numprogs > 1) return NULL;
	j = calloc(1, sizeof(*j)); j->pf = progfuncs; j->ps = ps; j->st = pr_statements32; j->ns = ns; j->nf = nf; j->ng = ng; j->G = (int*)pr_globals; j->strings = progfuncs->funcs.stringtable;
	j->flag = calloc(1, ng+16); j->fend = malloc((nf+1)*sizeof(int)); j->fn = calloc(nf+1, sizeof(*j->fn));
	for (i = 0; i < nf; i++) if (ps->functions[i].locals > ml) ml = ps->functions[i].locals;
	j->map = malloc((ng+16)*sizeof(int)); memset(j->map, 0xff, (ng+16)*sizeof(int));
	if (!J64_Recall(j)) {J64_Analyse(j); J64_Remember(j);}
	data = ((size_t)(nf+JP_COUNT+64)*8+4095)&~(size_t)4095; j->memsize = data+(48u<<20);
#ifdef _WIN32
	j->mem = VirtualAlloc(NULL, j->memsize, MEM_RESERVE|MEM_COMMIT, PAGE_READWRITE);
#else
	j->mem = mmap(NULL, j->memsize, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE, -1, 0); if (j->mem == MAP_FAILED) j->mem = NULL;
#endif
	if (!j->mem || (size_t)ml*MAX_STACK_DEPTH > LOCALSTACK_SIZE) {J64_Free(j); return NULL;}
	j->pool = (void**)j->mem; j->tab = j->pool+JP_COUNT; j->code = j->mem+data; j->hotend = 28u<<20; j->cold = j->hotend; j->coldend = 48u<<20;
	j->pool[JP_BUILTINS] = (void*)externs->globalbuiltins; j->pool[JP_SLOW] = (void*)J64_Slow; j->pool[JP_STRCMP] = (void*)J64_StrCmp; j->pool[JP_LAZY] = (void*)J64_Lazy;
	J64_Stubs(j);
	for (i = 0; i < nf; i++) j->tab[i] = j->code+j->lazyp;
	if (!J64_Protect(j, 0, j->hot, 0)) {J64_Free(j); return NULL;}	//not allowed here: interpreted
	J64_Unwind(j, 1);
	j->tnew = J64_Now()-t;
	return j;
}

static void *J64_At(struct jit64_s *j, progfuncs_t *progfuncs, int s)	//the machine code for statement s of the running function
{
	const mfunction_t *f = prinst.pr_xfunction; int k = f-j->ps->functions, lo, hi; j64fn_t *fn;
	if ((unsigned)k >= (unsigned)j->nf) return NULL;
	fn = j->fn+k;
	if (!fn->entry && !J64_Compile(j, k)) return NULL;
	if (s == f->first_statement) return j->code+fn->body;
	for (lo = 0, hi = fn->ncont-1; lo <= hi;)
	{
		int m = (lo+hi)>>1;
		if (fn->cont[m].s == s) return j->code+fn->cont[m].ofs;
		if (fn->cont[m].s < s) lo = m+1; else hi = m-1;
	}
	return NULL;
}
static int J64_Run(struct jit64_s *j, progfuncs_t *progfuncs, int s, int *runaway)
{
	j64ctx_t c;
	while (!progfuncs->funcs.debug_trace && !prinst.watch_ptr && !prinst.profiling)
	{
		void *at = J64_At(j, progfuncs, s+1);
		if (at)
		{
			c.G = j->G; c.frame = &prinst.pr_stack[prinst.pr_depth]; c.anchor = (char*)progfuncs+J64_ANCH; c.strings = j->strings;
			c.locals = &prinst.localstack[prinst.localstack_used]; c.numed = externs->num_edicts; c.runaway = *runaway;
			j->nenter++;
			s = j->enter(at, &c); *runaway = c.runaway;
			if (c.act == J64_LEAVE)
			{
				s = PR_LeaveFunction(progfuncs);
				if (prinst.pr_depth == prinst.exitdepth) {prinst.pr_xstatement = s; return -1;}
				continue;
			}
			if (c.act == J64_RESUME)
			{
				PR_SwitchProgsParms(progfuncs, (progsnum_t)progfuncs->funcs.callprogs);
				s = prinst.pr_xstatement;
				if (s == -1) return -1;
				continue;
			}
			j->nbail++;
			s--;
		}
		s = PR_ExecuteCode32(progfuncs, s, runaway);
		if (s == -1) return -1;
	}
	return s;
}
