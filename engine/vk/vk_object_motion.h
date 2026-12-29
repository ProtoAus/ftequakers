/*FTESurf Patch 3014: motion for what moves by itself (included by vk_backend.c). VK_MotionVectors works out from the depth
  and the two cameras where each pixel was a frame ago, which is right for the map and for nothing that moves in it: FSR 3.1,
  FSR 4 and DLSS then looked for another player's, a train's or a thrown knife's last picture in the wrong place, and smeared
  it. Here each such thing is drawn once more, into the motion picture and only where it is what the scene shows, with where
  it stood in the frame before. A model's pose counts as standing still: its limbs move with the body.
  Only while a pass that asks for motion runs.*/
cvar_t vk_object_motion = CVARFD("vk_object_motion", "1", CVAR_NOTFROMSERVER,
	"Vulkan with FSR 3.1, FSR 4 or DLSS: 1 tells them how players, trains and other moving things move, so that these don't smear. 0 tells them only how the camera moves. 2 also says once a second what it found.");
#define VK_MOVERS 1024			//things a view keeps the place of
#define VK_MOVER_DRAWS 1024
#define VK_MOVER_HASH 512
#define VK_MOVER_LEAP 512		//units in one frame: it was put there and did not move there
struct vk_mover
{
	const entity_t *ent;		//this frame's only
	const model_t *model;
	int key;					//entity_t::keynum
	unsigned int nth;			//of those with the same key and model, in the order they are drawn
	short nextent, nextkey;		//in their hash chains, -1 ends
	qboolean moved;
	float m[16], was[16];
};
static struct vk_moverview
{
	unsigned int count;
	short byent[VK_MOVER_HASH], bykey[VK_MOVER_HASH];
	struct vk_mover e[VK_MOVERS];
} vk_moverviews[2];
static struct
{
	qboolean want;				//by the view that is drawn next, or being drawn
	unsigned int view;			//vk_moverviews[view & 1] is that one's
	unsigned int frame;			//scr_frame_serial when it was filled
	unsigned int count;
	struct {batch_t *batch; const struct vk_mover *mover;} draw[VK_MOVER_DRAWS];
	float projection[16], modelview[16];
	unsigned int flipcull;
	shader_t *shader;
} vk_movers;

void VKBE_WantObjectMotion(qboolean want)
{
	vk_movers.want = want && vk_object_motion.ival > 0;
	vk_movers.count = 0;
}
//the shaders and the maps go (vid_restart)
void VKBE_ForgetObjectMotion(void)
{
	if (vk_movers.shader)
		R_UnloadShader(vk_movers.shader);
	memset(&vk_movers, 0, sizeof(vk_movers));
}
static struct vk_mover *VKBE_Mover(struct vk_moverview *now, const struct vk_moverview *before, const entity_t *e)
{
	const unsigned int entslot = (unsigned int)((uintptr_t)e >> 4) * 2654435761u >> 23;
	const unsigned int keyslot = ((unsigned int)e->keynum * 2654435761u ^ (unsigned int)((uintptr_t)e->model >> 5) * 40503u) >> 23;
	struct vk_mover *v;
	float mvp[16], moved = 0;
	int i;
	for (i = now->byent[entslot]; i >= 0; i = now->e[i].nextent)
		if (now->e[i].ent == e)
			return &now->e[i];
	if (now->count == VK_MOVERS)
		return NULL;
	v = &now->e[now->count];
	v->ent = e;
	v->model = e->model;
	v->key = e->keynum;
	v->nth = 0;
	v->moved = false;
	for (i = now->bykey[keyslot]; i >= 0; i = now->e[i].nextkey)
		if (now->e[i].key == v->key && now->e[i].model == v->model)
			v->nth++;
	v->nextent = now->byent[entslot];
	v->nextkey = now->bykey[keyslot];
	now->byent[entslot] = now->bykey[keyslot] = now->count++;
	VKBE_EntityMatrices(e, e->model, v->m, mvp);
	for (i = before ? before->bykey[keyslot] : -1; i >= 0; i = before->e[i].nextkey)
	{
		const struct vk_mover *old = &before->e[i];
		if (old->key != v->key || old->model != v->model || old->nth != v->nth)
			continue;
		memcpy(v->was, old->m, sizeof(v->was));
		for (i = 0; i < 12; i++)
			moved = max(moved, fabs(v->m[i] - v->was[i]) * 100);	//a turn, a hundred units out
		for (; i < 15; i++)
			moved = max(moved, fabs(v->m[i] - v->was[i]));
		v->moved = moved > 0.01f && fabs(v->m[12] - v->was[12]) + fabs(v->m[13] - v->was[13]) + fabs(v->m[14] - v->was[14]) < VK_MOVER_LEAP;
		break;
	}
	return v;
}
//The main view, before it draws its opaque things: what of them moved since the last one.
static void VKBE_CollectMovers(batch_t **batches)
{
	struct vk_moverview *now = &vk_moverviews[++vk_movers.view & 1];
	const struct vk_moverview *before = (vk_movers.frame + 1 == scr_frame_serial) ? &vk_moverviews[(vk_movers.view + 1) & 1] : NULL;
	const entity_t *last = NULL;
	const struct vk_mover *mover = NULL;
	batch_t *b;
	int sort;
	vk_movers.want = false;
	vk_movers.count = now->count = 0;
	vk_movers.frame = scr_frame_serial;
	memset(now->byent, -1, sizeof(now->byent));
	memset(now->bykey, -1, sizeof(now->bykey));
	memcpy(vk_movers.projection, r_refdef.m_projection_std, sizeof(vk_movers.projection));
	memcpy(vk_movers.modelview, r_refdef.m_view, sizeof(vk_movers.modelview));
	vk_movers.flipcull = r_refdef.flipcull;
	for (sort = SHADER_SORT_PORTAL; sort <= SHADER_SORT_SEETHROUGH; sort++)
		for (b = batches[sort]; b; b = b->next)
		{
			if (!b->ent || b->ent == &r_worldentity || !b->ent->keynum || !b->ent->model || (b->ent->flags & (RF_WEAPONMODEL | RF_DEPTHHACK)))
				continue;
			if (b->ent != last)
				mover = VKBE_Mover(now, before, last = b->ent);
			if (mover && mover->moved && vk_movers.count < VK_MOVER_DRAWS)
			{
				vk_movers.draw[vk_movers.count].batch = b;
				vk_movers.draw[vk_movers.count++].mover = mover;
			}
		}
	if (vk_object_motion.ival > 1)
	{
		static double told;
		unsigned int i, moved = 0;
		for (i = 0; i < now->count; i++)
			moved += now->e[i].moved;
		if (realtime < told || realtime > told + 1)
		{
			told = realtime;
			Con_Printf("object motion: %u things in view, %u moved, %u draws%s\n", now->count, moved, vk_movers.count, before ? "" : ", no frame before");
			for (i = 0; i < now->count; i++)
				if (now->e[i].moved)
					Con_Printf("  %i %s: %g %g %g\n", now->e[i].key, now->e[i].model->name, now->e[i].m[12] - now->e[i].was[12], now->e[i].m[13] - now->e[i].was[13], now->e[i].m[14] - now->e[i].was[14]);
		}
	}
}
static void VKBE_MoverMatrix(const double *pv, const float *m, float *out)
{
	int i, j, k;
	for (i = 0; i < 4; i++)
		for (j = 0; j < 4; j++)
		{
			double v = 0;
			for (k = 0; k < 4; k++)
				v += pv[k*4+j] * m[i*4+k];
			out[i*4+j] = v;
		}
}
/*VK_MotionVectors, with the motion picture bound and the scene's depth readable: prevpv and pv are the last view's and this
  one's, without jitter, size as VKBE_TAAUniforms'. vk.sourcedepth is the scene's.*/
void VKBE_DrawObjectMotion(const double *prevpv, const double *pv, const float *size)
{
	float oldprojection[16], oldview[16];
	const unsigned int oldflip = r_refdef.flipcull, oldforce = shaderstate.forcebeflags;
	const backendmode_t oldmode = shaderstate.mode;
	unsigned int i;
	if (!vk_movers.count || vk_movers.frame != scr_frame_serial)
		return;
	if (!vk_movers.shader)
		vk_movers.shader = R_RegisterShader("fte_object_motion", SUF_NONE,
			"{ program ftesurf_object_motion cull disable { map $sourcedepth nodepthtest } }");
	if (!vk_movers.shader || !vk_movers.shader->prog)
		return;
	if (R2D_Flush)
		R2D_Flush();
	memcpy(oldprojection, r_refdef.m_projection_std, sizeof(oldprojection));
	memcpy(oldview, r_refdef.m_view, sizeof(oldview));
	memcpy(r_refdef.m_projection_std, vk_movers.projection, sizeof(vk_movers.projection));	//with its jitter: the same pixels
	memcpy(r_refdef.m_view, vk_movers.modelview, sizeof(vk_movers.modelview));
	r_refdef.flipcull = vk_movers.flipcull;
	shaderstate.forcebeflags = 0;
	VKBE_SelectMode(BEM_STANDARD);
	vkbe_taa.active = true;
	Vector4Set(vkbe_taa.params, 0, 0, 0, 0);
	Vector4Copy(size, vkbe_taa.size);
	for (i = 0; i < vk_movers.count; i++)
	{
		batch_t *b = vk_movers.draw[i].batch;
		const struct vk_mover *v = vk_movers.draw[i].mover;
		if (b->ent != v->ent)
			continue;
		if (b->buildmeshes)
			b->buildmeshes(b);
		if (!b->mesh || b->meshes == b->firstmesh)
			continue;
		VKBE_MoverMatrix(prevpv, v->was, vkbe_taa.reproj);
		VKBE_MoverMatrix(pv, v->m, vkbe_taa.reprojfar);
		shaderstate.curentity = NULL;	//its block holds the matrices
		VKBE_PrepareBatch(b);
		if (!shaderstate.nummeshes)
			continue;
		shaderstate.flags = 0;
		shaderstate.curshader = vk_movers.shader->remapto;
		BE_DrawMeshChain_Internal();
	}
	vkbe_taa.active = false;
	memcpy(r_refdef.m_projection_std, oldprojection, sizeof(oldprojection));
	memcpy(r_refdef.m_view, oldview, sizeof(oldview));
	r_refdef.flipcull = oldflip;
	shaderstate.forcebeflags = oldforce;
	shaderstate.curentity = NULL;
	VKBE_SelectMode(oldmode);
	VKBE_SelectEntity(&r_worldentity);
}
