/* Exercise Mod_PHY_Ragdoll with two synthetic one-triangle solids, no game files.
   cc -DFTEPLUGIN -DMULTITHREAD -Iplugins -Iengine/{common,client,gl,server,qclib} \
      -ffunction-sections -Wl,--gc-sections tools/test_source_ragdoll.c -o test_source_ragdoll */
#include "../plugins/hl2/mod_phy.c"
#include <assert.h>

static plugcorefuncs_t core = {.Malloc = malloc, .Realloc = realloc, .Free = free};
plugcorefuncs_t *plugfuncs = &core;
void Con_DPrintf(const char *fmt, ...) {}
void Q_strlcpy(char *dst, const char *src, int size) { snprintf(dst, size, "%s", src); }
void CrossProduct(const vec3_t a, const vec3_t b, vec3_t out) { abort(); } // winding disabled in Mod_PHY_SolidPieces
void ClearBounds(vec3_t lo, vec3_t hi) { VectorSet(lo, 1, 1, 1); VectorSet(hi, -1, -1, -1); }
void AddPointToBounds(const vec3_t p, vec3_t lo, vec3_t hi)
{
	for (int i = 0; i < 3; ++i)
	{
		if (p[i] < lo[i]) lo[i] = p[i];
		if (p[i] > hi[i]) hi[i] = p[i];
	}
}

static void StripExtension(const char *src, char *dst, int size) { Q_strlcpy(dst, src, size); }
static const char *constraint;
static void *LoadFixture(const char *name, size_t *len)
{
	static const char solids[] = "solid { index 0 name root } solid { index 1 name arm } ";
	// Little-endian VPHY: surface at 32, leaf at 80, ledge at 108, triangle at 124, points at 140.
	static const qbyte solid[188] = {
		184, [4]='V','P','H','Y', [9]=1, [64]=48, [76]='I','V','P','S', [84]=28,
		[108]=32, [120]=1, [132]=1, [136]=2, [158]=128,63, [178]=128,63
	};
	size_t off = 16 + 2*sizeof(solid);
	*len = off + strlen(solids) + strlen(constraint);
	qbyte *file = calloc(1, *len);
	file[0] = 16;
	file[8] = 2;
	memcpy(file+16, solid, sizeof(solid));
	memcpy(file+16+sizeof(solid), solid, sizeof(solid));
	memcpy(file+off, solids, strlen(solids));
	memcpy(file+off+strlen(solids), constraint, strlen(constraint));
	return file;
}

int main(void)
{
	static model_t model;
	plugfsfuncs_t fs = {.LoadFile = LoadFixture};
	plugmodfuncs_t mod = {.StripExtension = StripExtension};
	srcragdoll_t doll;
	constraint = "ragdollconstraint { parent 0 child 1 \"xmin\" \"-15\" \"xmax\" \"35\" "
	             "ymax 10 ymin -20 zmin -2.5 zmax 90 }";
	assert(Mod_PHY_Ragdoll(&model, &fs, &mod, &doll));
	assert(doll.numsolids == 2 && doll.numconstraints == 1);
	const srcragconstraint_t *c = &doll.constraint[0];
	assert(c->parent == 0 && c->child == 1);
	assert(c->limit[0][0] == -15 && c->limit[0][1] == 35);
	assert(c->limit[1][0] == -20 && c->limit[1][1] == 10);
	assert(c->limit[2][0] == -2.5 && c->limit[2][1] == 90);
	constraint = "ragdollconstraint { parent 0 child 1 zmin 0 zmax 120 }";
	assert(Mod_PHY_Ragdoll(&model, &fs, &mod, &doll));
	assert(!c->limit[0][1] && !c->limit[1][1] && !c->limit[2][0] && c->limit[2][1] == 120);
	constraint = "";
	assert(!Mod_PHY_Ragdoll(&model, &fs, &mod, &doll));
	puts("Source ragdoll: independent XYZ stops, single-axis hinge and absent-constraint fallback passed");
}
