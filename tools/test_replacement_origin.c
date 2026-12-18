// Run with test_replacement_origin.py. The generated include is unmodified engine code.
#include "quakedef.h"

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(2); } } while (0)

server_t sv;
server_static_t svs;
client_t *host_client;
client_static_t cls;
client_state_t cl;
cvar_t cl_shownet;
entity_state_t nullentitystate;
unsigned int cl_deltacount[MAX_PRECACHE_MODELS];
sizebuf_t net_message, *msg_readmsg;
qboolean msg_badread;

// First and last legal seats, one past the limit, a tracked player and a bystander.
enum { OWNER = 1, LAST = MAX_SPLITS, EXTRA, TRACK, OTHER, COUNT };
static client_t clients[OTHER];
static edict_t edicts[COUNT];
static typeof(*edicts[0].xv) vars[COUNT];
static entity_state_t current[COUNT], sent[COUNT], received[COUNT];
static packet_entities_t snapshot;
static unsigned int pending[COUNT], wire[COUNT];
static quint64_t csqc[COUNT];
static client_frame_t frames[UPDATE_BACKUP];
static struct resendinfo_s records[UPDATE_BACKUP][COUNT];
static qbyte data[512];

// Fixed storage; no VM, bones, tagged entities or compressed streams in this fixture.
#undef EDICT_NUM_PB
#define EDICT_NUM_PB(vm, n) (&edicts[n])
#undef BZ_Malloc
#undef BZ_Realloc
#define BZ_Malloc(...) (abort(), (void *)0)
#define BZ_Realloc(...) (abort(), (void *)0)
#define Z_Free(p) REQUIRE(!(p))
#define AllocateBoneSpace(...) (abort(), (short *)0)
#define SV_ExpandNackFrames(...) abort()
#define MSG_WriteEntity(...) abort()
#define MSGCL_ReadEntity() (abort(), 0)
#define MSG_ReadBits(bits) (abort(), 0)
#define Sys_Error(...) abort()
#define Sys_Printf(...) abort()
#define Host_EndGame(...) abort()
#define Con_Printf(...) abort()
#define Con_DPrintf(...) abort()
#define Con_ThrottlePrintf(timer, ...) ((void)(timer), abort())
#include "replacement.inc"

#define XYZ (UF_ORIGINXY | UF_ORIGINZ)
#define MOVE (UF_PREDINFO | UF_SV_MOVETYPE)

static void Setup(int coordtype, unsigned int ez)
{
	memset(clients, 0, sizeof(clients));
	memset(vars, 0, sizeof(vars));
	memset(current, 0, sizeof(current));
	memset(pending, 0, sizeof(pending));
	memset(frames, 0, sizeof(frames));
	sv.allocated_client_slots = svs.allocated_client_slots = OTHER;
	svs.clients = host_client = clients;
	host_client->protocol = SCP_QUAKEWORLD;
	host_client->fteprotocolextensions2 = cls.fteprotocolextensions2 = PEXT2_REPLACEMENTDELTAS | PEXT2_PREDINFO;
	host_client->ezprotocolextensions1 = cls.ezprotocolextensions1 = ez;
	host_client->pendingdeltabits = pending;
	host_client->pendingcsqcbits = csqc;
	host_client->frameunion.frames = frames;
	host_client->sentents.entities = sent;
	host_client->sentents.max_entities = host_client->sentents.num_entities = COUNT;
	snapshot.entities = current + 1;
	snapshot.num_entities = OTHER;
	net_message.data = data;
	net_message.prim.coordtype = coordtype;
	for (int i = 1; i < COUNT; i++)
	{
		clients[i-1].name = "";
		if (i < EXTRA)
			clients[i-1].controlled = &clients[i];
		if (i == OWNER || i == LAST || i == EXTRA) // empty seats in between
			clients[i-1].edict = &edicts[i];
		edicts[i].entnum = current[i].number = i;
		edicts[i].xv = &vars[i];
		current[i].u.q1.pmovetype = 3;
		sent[i] = received[i] = current[i];
	}
	VectorSet(current[OWNER].origin, 128.125f, -321.5f, 64.25f);
	VectorSet(current[LAST].origin, -183.75f, 44.125f, -38.5f);
}

// Decode into scratch even for the dropped datagram, but do not commit its state.
static client_frame_t *Emit(int budget, qboolean overflow, qboolean deliver)
{
	int sequence = ++host_client->netchan.incoming_sequence;
	client_frame_t *frame = &frames[sequence & UPDATE_MASK];
	frame->resend = records[sequence & UPDATE_MASK];
	frame->maxresend = COUNT;
	SZ_Clear(&net_message);
	net_message.maxsize = budget;
	REQUIRE(SVFTE_EmitPacketEntities(host_client, &snapshot, &net_message) == overflow);
	REQUIRE(!net_message.overflowed && net_message.cursize <= budget);
	MSG_BeginReading(&net_message, net_message.prim);
	REQUIRE(MSG_ReadByte() == svcfte_updateentities);
	REQUIRE(MSG_ReadFloat() == sv.world.physicstime);
	memset(wire, 0, sizeof(wire));
	for (unsigned int i = 0; i < frame->numresend; i++)
	{
		unsigned int index = (unsigned short)MSG_ReadShort(), n = index & 0x7fff;
		REQUIRE(n > 0 && n < COUNT && n == frame->resend[i].entnum);
		if (index & 0x8000)
		{
			REQUIRE(frame->resend[i].bits == UF_SV_REMOVE);
			if (deliver) memset(&received[n], 0, sizeof(received[n]));
			continue;
		}
		int pos = MSG_GetReadCount();
		entity_state_t decoded;
		REQUIRE(pos < net_message.cursize);
		wire[n] = data[pos];
		if (wire[n] & UF_EXTEND1)
		{
			REQUIRE(pos + 1 < net_message.cursize);
			wire[n] |= data[pos+1] << 8;
		}
		CLFTE_ReadDelta(n, &decoded, &received[n], &edicts[n].baseline, &snapshot, NULL);
		REQUIRE(!msg_badread);
		if (deliver) received[n] = decoded;
	}
	REQUIRE(MSG_ReadShort() == 0 && !msg_badread && MSG_GetReadCount() == net_message.cursize);
	return frame;
}

static int AtDestination(int n)
{
	return !memcmp(received[n].origin, current[n].origin, sizeof(current[n].origin));
}

static int Test(int coordtype, unsigned int ez)
{
	Setup(coordtype, ez);
	client_frame_t *lost = Emit(sizeof(data), false, false);
	REQUIRE(lost->numresend == 2 && wire[OWNER] == (XYZ | UF_PREDINFO) && wire[LAST] == XYZ);
	REQUIRE(!AtDestination(OWNER) && !AtDestination(LAST) && !pending[OWNER] && !pending[LAST]);
	client_frame_t *next = Emit(sizeof(data), false, true); // no ACK or lost-frame requeue yet
	printf("coord=%d ez=%u next bytes=%d deltas=%u owner=%#x repaired=%d last=%#x repaired=%d\n",
		coordtype, ez, net_message.cursize, next->numresend, wire[OWNER], AtDestination(OWNER), wire[LAST], AtDestination(LAST));
	if (!AtDestination(OWNER) || !AtDestination(LAST))
		return 1;
	REQUIRE(next->numresend == 2 && wire[OWNER] == (XYZ | UF_PREDINFO) && wire[LAST] == XYZ);
	REQUIRE(next->resend[0].bits == (XYZ | MOVE) && next->resend[1].bits == XYZ);
	REQUIRE(net_message.cursize == 7 + 2*3 + 2 + 6*(ez ? 4 : (coordtype & COORDTYPE_SIZE_MASK)));

	SV_RequeueFrame(host_client, next);
	REQUIRE(!next->numresend && pending[OWNER] == (XYZ | MOVE) && pending[LAST] == XYZ);
	REQUIRE(!Emit(SV_REPLACEMENT_ENTITY_ADMISSION + 4, true, true)->numresend);
	REQUIRE(pending[OWNER] == (XYZ | MOVE) && pending[LAST] == XYZ);
	REQUIRE(Emit(SV_ReplacementEntityReserve(host_client), true, true)->numresend == 1);
	REQUIRE(!pending[OWNER] && pending[LAST] == XYZ && host_client->nextdeltaindex == LAST);
	REQUIRE(Emit(sizeof(data), false, true)->numresend == 2 && !pending[LAST]);

	// The controller stays cached but absent; the last seat is explicitly removed.
	for (int i = OWNER; i < LAST; i++)
		vars[i].pvsflags = PVSF_NOREMOVE;
	snapshot.entities = current + EXTRA;
	snapshot.num_entities = COUNT - EXTRA;
	host_client->spec_track = TRACK;
	current[OTHER].origin[2] = 17;
	next = Emit(sizeof(data), false, true);
	REQUIRE(next->numresend == 3 && sent[OWNER].number == OWNER && !wire[OWNER]);
	REQUIRE(next->resend[0].entnum == LAST && !received[LAST].number && !wire[EXTRA]);
	REQUIRE(wire[TRACK] == UF_PREDINFO && wire[OTHER] == UF_ORIGINZ);

	// Reappearance uses the baseline, not a forced full origin or a stale prior state.
	edicts[LAST].baseline = current[LAST];
	snapshot.entities = current + 1;
	snapshot.num_entities = OTHER;
	host_client->spec_track = 0;
	next = Emit(sizeof(data), false, true);
	REQUIRE(next->numresend == 2 && next->resend[1].bits == UF_RESET);
	REQUIRE(wire[LAST] == (UF_RESET | UF_EXTEND1) && AtDestination(LAST));
	return 0;
}

int main(void)
{
	int failed = Test(COORDTYPE_FIXED_13_3, 0);
	failed += Test(COORDTYPE_FLOAT_32, 0);
	failed += Test(COORDTYPE_FIXED_13_3, EZPEXT1_FLOATENTCOORDS);
	printf("replacement origin: %d/3 variants passed\n", 3 - failed);
	return failed != 0;
}
