/* FTESurf Patch 1467: com_bih.c's clip flags (set by the Source mover) and probe record, one set a thread: a
 * tas_rollout_batch worker binds its own (BIH_ThreadState). Separate from com_bih.h, which has no include guard
 * and which pm_source.c does not include. Pointer, not thread-local objects: see pm_thread.h. */
#ifndef COM_BIH_TS_H
#define COM_BIH_TS_H
typedef struct
{
	int sourceclip, phybrushes, phyfix, phypick;	//Patches 492, 764, 888, 1248
	int probe_plane;			/*0 face, 1 back slab, 2-4 in-plane edge, 5-13 bevel, 100-105 axial, -1 not a triangle*/
	int probe_kind;				/*0 nothing, 1 BIH_TRIANGLE, 2 BIH_BRUSH, 3 BIH_PATCHBRUSH*/
	index_t probe_idx[3];
	struct model_s *probe_model;	/*NULL = world/top level, else the submodel (the prop)*/
	vec3_t probe_norm;
	vec3_t probe_tri[3];
	vec3_t probe_modelorg;
	unsigned int probe_contents;
	unsigned int probe_seq;
	char probe_surf[32];
	int oldwind;				//Patch 1630: 1 = Patch 256's winding (Source movers below 13); last, so positional initializers keep their fields
	int vphys;					//Patch 1713: 1 = boxes meet a submodel's vphysalt (Source movers from 15); appended for the same reason
	int oldbevel;				//Patch 1748: 1 = a BIH_BRUSHPAIR traces its old brush (Source movers below 16); appended likewise
	int vphysmdl;				//Patch 1812: 1 = boxes meet a Source MODEL's vphysalt too (its .phy as brushes; Source movers from 17)
	int vbspgeopick;			//Mover 18: pick a VBSP box sweep's plane by unadjusted entry.
	int oldscale;				//Patch 2150: 1 = a BIH_MODELSCALED prop traces its scale-1 hull (Source movers below 19); appended likewise
	int solidends;				//Patch 2754: 1 = the caller drops a sweep that starts solid, so its walk may end there (PMSrc_FindRecoveryPlane)
} bih_tstate_t;
#if defined(__GNUC__) || defined(__clang__)
#define FTE_TLS __thread
#define FTE_TLS_OK
#elif defined(_MSC_VER)
#define FTE_TLS __declspec(thread)
#define FTE_TLS_OK
#else
#define FTE_TLS		/* no per-thread storage: tas_rollout_batch keeps to one thread */
#endif
extern FTE_TLS bih_tstate_t *bih_ts;
size_t BIH_ThreadStateSize(void);
void BIH_ThreadState(void *state);	//NULL: the main one
#define bih_sourceclip		(bih_ts->sourceclip)
#define bih_phybrushes		(bih_ts->phybrushes)
#define bih_phyfix			(bih_ts->phyfix)
#define bih_phypick			(bih_ts->phypick)
#define bih_oldwind			(bih_ts->oldwind)
#define bih_vphys			(bih_ts->vphys)
#define bih_oldbevel		(bih_ts->oldbevel)
#define bih_vphysmdl		(bih_ts->vphysmdl)
#define bih_vbspgeopick		(bih_ts->vbspgeopick)
#define bih_oldscale		(bih_ts->oldscale)
#define bih_solidends		(bih_ts->solidends)
#define bih_probe_plane		(bih_ts->probe_plane)
#define bih_probe_kind		(bih_ts->probe_kind)
#define bih_probe_idx		(bih_ts->probe_idx)
#define bih_probe_model		(bih_ts->probe_model)
#define bih_probe_norm		(bih_ts->probe_norm)
#define bih_probe_tri		(bih_ts->probe_tri)
#define bih_probe_modelorg	(bih_ts->probe_modelorg)
#define bih_probe_contents	(bih_ts->probe_contents)
#define bih_probe_seq		(bih_ts->probe_seq)
#define bih_probe_surf		(bih_ts->probe_surf)
//FTESurf Patch 2724: BIH_LeafClaims answers for traces that reach at most half this far from their origin (pmovetst.c asks for no more)
#define BIH_CLAIMREACH	1024.0f
#endif
