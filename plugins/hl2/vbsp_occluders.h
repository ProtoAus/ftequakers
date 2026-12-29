/*
FTESurf Patch 2819: Source's func_occluder (LUMP_OCCLUSION), included by mod_vbsp.c.

A mapper puts these brushes inside walls and roofs: what lies wholly behind one is not drawn. This engine had only the
map's PVS and the view's edges, so on the six maps that have them a prop behind a wall was drawn: 3012 of them in one
view of surf_and_subscribe, 2.3 ms of its 3.5.

Behind one, as the eye sees it: inside every plane through the eye and an edge of its outline, and on the far side of
every face that looks at the eye. That holds for a convex solid, whole or with faces missing (an edge no other facing
polygon shares is outline), and for a flat polygon; a brush that is neither is taken polygon by polygon. Only the main
view asks: a reflection or a portal clips away the wall that hides.
*/
typedef struct
{
	vec3_t normal;	//out of the brush
	float dist;
	vec3_t centre;
	float area;
} vocc_poly_t;
typedef struct
{
	vec3_t v[2];
	int poly[2];	//those that share it; [1] is -1 for an edge of one alone
} vocc_edge_t;
typedef struct
{
	vec3_t mins, maxs;
	int firstpoly, numpolys, firstedge, numedges;
} vocc_t;
struct vbsp_occluders_s
{
	int num, numpolys, numedges;
	vocc_t *occ;
	vocc_poly_t *polys;
	vocc_edge_t *edges;
};

#define VOCC_POLYS	64		//of one occluder: more, and it is taken polygon by polygon
#define VOCC_PLANES	32		//of one outline and its facing polygons: more, and it hides nothing
#define VOCC_VIEW	24		//occluders one view uses, the largest on screen first
#define VOCC_FACING	1		//units in front of a face's plane before it counts as facing the eye
#define VOCC_BEHIND	0.5		//units a box must be inside each plane
//The view is about 2.4 steradians at fov 100. As Source does by default: no occluder that is small on screen, and no prop
//that is large there is ever left out, so nothing near the player can go.
#define VOCC_MINSIZE	0.05
#define VOCC_MAXPROP	0.1

static struct
{
	int num;
	struct
	{
		float size;
		int numplanes;
		vec4_t plane[VOCC_PLANES];	//normal inwards: hidden is normal.p >= [3]
	} view[VOCC_VIEW];
} vbsp_occview;

typedef struct
{	//as read, before it is packed into struct vbsp_occluders_s
	const vec3_t *verts[VOCC_POLYS][32];
	int numverts[VOCC_POLYS];
	vec4_t plane[VOCC_POLYS];
	int num;
} vocc_in_t;

static qboolean VBSP_OccSamePoint(const float *a, const float *b)
{
	return fabs(a[0]-b[0]) < 0.1 && fabs(a[1]-b[1]) < 0.1 && fabs(a[2]-b[2]) < 0.1;
}

//every vertex on or behind every face: the facing part of it then has a convex outline
static qboolean VBSP_OccConvex(const vocc_in_t *in, const int *which, int n)
{
	int i, j, k;
	for (i = 0; i < n; i++)
		for (j = 0; j < n; j++)
			for (k = 0; k < in->numverts[which[j]]; k++)
				if (DotProduct(*in->verts[which[j]][k], in->plane[which[i]]) - in->plane[which[i]][3] > 0.25)
					return false;
	return true;
}

static void VBSP_OccAdd(struct vbsp_occluders_s *occ, const vocc_in_t *in, const int *which, int n)
{
	vocc_t *o = &occ->occ[occ->num++];
	int i, j, k, e;
	o->firstpoly = occ->numpolys;
	o->firstedge = occ->numedges;
	o->numpolys = n;
	VectorSet(o->mins, 1e30, 1e30, 1e30);
	VectorSet(o->maxs, -1e30, -1e30, -1e30);
	for (i = 0; i < n; i++)
	{
		vocc_poly_t *p = &occ->polys[occ->numpolys++];
		int w = which[i], nv = in->numverts[w];
		vec3_t a, b, c;
		VectorCopy(in->plane[w], p->normal);
		p->dist = in->plane[w][3];
		VectorClear(p->centre);
		p->area = 0;
		for (j = 0; j < nv; j++)
		{
			const float *v0 = *in->verts[w][j], *v1 = *in->verts[w][(j+1)%nv];
			AddPointToBounds(v0, o->mins, o->maxs);
			VectorMA(p->centre, 1.0/nv, v0, p->centre);
			if (j && j < nv-1)
			{
				VectorSubtract(v0, *in->verts[w][0], a);
				VectorSubtract(v1, *in->verts[w][0], b);
				CrossProduct(a, b, c);
				p->area += VectorLength(c) * 0.5;
			}
			if (VBSP_OccSamePoint(v0, v1))
				continue;
			for (k = o->firstedge, e = -1; k < occ->numedges && e < 0; k++)
				if (occ->edges[k].poly[1] < 0 && occ->edges[k].poly[0] != i &&
					((VBSP_OccSamePoint(occ->edges[k].v[0], v0) && VBSP_OccSamePoint(occ->edges[k].v[1], v1)) ||
					 (VBSP_OccSamePoint(occ->edges[k].v[0], v1) && VBSP_OccSamePoint(occ->edges[k].v[1], v0))))
					e = k;
			if (e >= 0)
				occ->edges[e].poly[1] = i;
			else
			{
				VectorCopy(v0, occ->edges[occ->numedges].v[0]);
				VectorCopy(v1, occ->edges[occ->numedges].v[1]);
				occ->edges[occ->numedges].poly[0] = i;
				occ->edges[occ->numedges].poly[1] = -1;
				occ->numedges++;
			}
		}
	}
	o->numedges = occ->numedges - o->firstedge;
}

//A brush of its own at a time: the polygons that touch at an edge
static void VBSP_OccAddParts(struct vbsp_occluders_s *occ, const vocc_in_t *in)
{
	int part[VOCC_POLYS], which[VOCC_POLYS];
	int i, j, k, l, n;
	qboolean again;
	for (i = 0; i < in->num; i++)
		part[i] = i;
	do
	{
		again = false;
		for (i = 0; i < in->num; i++)
			for (j = i+1; j < in->num; j++)
			{
				int shared = 0;
				if (part[i] == part[j])
					continue;
				for (k = 0; k < in->numverts[i]; k++)
					for (l = 0; l < in->numverts[j]; l++)
						shared += VBSP_OccSamePoint(*in->verts[i][k], *in->verts[j][l]);
				if (shared >= 2)
				{
					n = max(part[i], part[j]);
					l = min(part[i], part[j]);
					for (k = 0; k < in->num; k++)
						if (part[k] == n)
							part[k] = l;
					again = true;
				}
			}
	} while (again);
	for (i = 0; i < in->num; i++)
	{
		for (j = 0, n = 0; j < in->num; j++)
			if (part[j] == i)
				which[n++] = j;
		if (n && VBSP_OccConvex(in, which, n))
			VBSP_OccAdd(occ, in, which, n);
		else for (j = 0; j < n; j++)
			VBSP_OccAdd(occ, in, &which[j], 1);
	}
}

//Which occluders may be used: not one that starts switched off, nor one an output names (this side never hears of it).
static void VBSP_OccActive(const qbyte *entdata, size_t entlen, qbyte *active, int num)
{
	char *text, key[1024], token[4096], name[256];
	const char *data;
	struct {int num; char name[256];} *named;
	int i, numnamed = 0, pass;
	memset(active, 0, num);
	if (!entlen || !(text = plugfuncs->Malloc(entlen+1)))
		return;
	named = plugfuncs->Malloc(sizeof(*named)*num);
	memcpy(text, entdata, entlen);
	text[entlen] = 0;
	for (pass = 0; pass < 2 && (!pass || numnamed); pass++)
	{
		for (data = text; (data = cmdfuncs->ParseToken(data, token, sizeof(token), NULL)) && *token == '{'; )
		{
			int occnum = -1;
			qboolean occluder = false, on = true;
			*name = 0;
			while ((data = cmdfuncs->ParseToken(data, key, sizeof(key), NULL)) && *key != '}')
			{
				if (!(data = cmdfuncs->ParseToken(data, token, sizeof(token), NULL)))
					break;
				if (pass)
				{	//"OnSomething" "name,input,..." or with \x1b between
					size_t l = strcspn(token, ",\x1b");
					if (token[l])
						for (i = 0; i < numnamed; i++)
							if ((l == strlen(named[i].name) && !Q_strncasecmp(token, named[i].name, l)) ||
								(l && token[l-1] == '*' && !Q_strncasecmp(token, named[i].name, l-1)))
								active[named[i].num] = false;
				}
				else if (!Q_strcasecmp(key, "classname"))
					occluder = !Q_strcasecmp(token, "func_occluder");
				else if (!Q_strcasecmp(key, "occludernumber"))
					occnum = atoi(token);
				else if (!Q_strcasecmp(key, "StartActive"))
					on = atoi(token) != 0;
				else if (!Q_strcasecmp(key, "targetname"))
					Q_strlcpy(name, token, sizeof(name));
			}
			if (!data)
				break;
			if (!pass && occluder && occnum >= 0 && occnum < num && !active[occnum])
			{
				active[occnum] = on;
				if (on && *name)
				{
					named[numnamed].num = occnum;
					Q_strlcpy(named[numnamed++].name, name, sizeof(named->name));
				}
			}
		}
	}
	plugfuncs->Free(named);
	plugfuncs->Free(text);
}

//LUMP_OCCLUSION: int n, n * {flags, firstpoly, polycount, mins, maxs, (v2) area}, int, polys {firstindex, count, plane}, int, vertex indices
static void VBSP_LoadOccluders(model_t *mod, qbyte *mod_base, size_t basesize, vlump_t *lumps)
{
	vbspinfo_t *prv = mod->meshinfo;
	const vlump_t *l = &lumps[VLUMP_OCCLUSION];
	const qbyte *base = mod_base + l->fileofs;
	const int *data, *polys, *idx;
	const size_t words = l->filelen / 4;
	size_t n, np, ni, stride, at, i, j, k;
	struct vbsp_occluders_s *occ;
	qbyte *active;
	int *copy;
	vocc_in_t *in;
	double start = plugfuncs->GetSeconds();

	prv->occluders = NULL;
	if (l->version < 1 || l->version > 2 || words < 3 || (size_t)l->fileofs + l->filelen > basesize ||
		(size_t)lumps[VLUMP_ENTITIES].fileofs + lumps[VLUMP_ENTITIES].filelen > basesize || !(copy = plugfuncs->Malloc(words*4)))
		return;
	for (i = 0; i < words; i++)
	{
		memcpy(&copy[i], base + i*4, 4);
		copy[i] = LittleLong(copy[i]);
	}
	data = copy;
	stride = (l->version >= 2) ? 10 : 9;
	n = data[0];
	at = 1 + n*stride;
	if (!n || n > 4096 || at >= words)
		goto done;
	np = data[at];
	polys = data + at + 1;
	at += 1 + np*3;
	if (np > 65536 || at >= words)
		goto done;
	ni = data[at];
	idx = data + at + 1;
	if (ni > 1u<<20 || at + 1 + ni > words)
		goto done;

	in = plugfuncs->Malloc(sizeof(*in));
	active = plugfuncs->Malloc(n);
	VBSP_OccActive(mod_base + lumps[VLUMP_ENTITIES].fileofs, lumps[VLUMP_ENTITIES].filelen, active, n);
	occ = plugfuncs->GMalloc(&mod->memgroup, sizeof(*occ));
	occ->occ = plugfuncs->GMalloc(&mod->memgroup, sizeof(*occ->occ)*(np ? np : 1));
	occ->polys = plugfuncs->GMalloc(&mod->memgroup, sizeof(*occ->polys)*(np ? np : 1));
	occ->edges = plugfuncs->GMalloc(&mod->memgroup, sizeof(*occ->edges)*(ni ? ni : 1));
	for (i = 0; i < n; i++)
	{
		size_t first = (unsigned int)data[1 + i*stride + 1], count = (unsigned int)data[1 + i*stride + 2];
		if (!active[i] || first > np || count > np - first)
			continue;
		in->num = 0;
		for (j = first; j < first + count; j++)
		{
			size_t v = (unsigned int)polys[j*3], nv = (unsigned int)polys[j*3+1], p = (unsigned int)polys[j*3+2];
			if (nv < 3 || nv > countof(in->verts[0]) || v > ni || nv > ni - v || p >= mod->numplanes)
				continue;
			for (k = 0; k < nv && (unsigned int)idx[v+k] < mod->numvertexes; k++)
				in->verts[in->num][k] = (const vec3_t*)&mod->vertexes[idx[v+k]].position;
			if (k < nv)
				continue;
			in->numverts[in->num] = nv;
			VectorCopy(mod->planes[p].normal, in->plane[in->num]);
			in->plane[in->num][3] = mod->planes[p].dist;
			if (++in->num == VOCC_POLYS)
			{
				VBSP_OccAddParts(occ, in);
				in->num = 0;
			}
		}
		VBSP_OccAddParts(occ, in);
	}
	if (occ->num)
		prv->occluders = occ;
	Con_DPrintf("%s: %u func_occluders, %i convex parts, %i polygons, %i edges, %.2f ms\n", mod->name, (unsigned)n, occ->num,
		occ->numpolys, occ->numedges, (plugfuncs->GetSeconds()-start)*1000);
	plugfuncs->Free(active);
	plugfuncs->Free(in);
done:
	plugfuncs->Free(copy);
}

//What this view's occluders hide, as planes. Nothing (num 0) for any view but the main one.
static void VBSP_OccludersView(vbspinfo_t *prv, refdef_t *r_refdef)
{
	const struct vbsp_occluders_s *occ = prv->occluders;
	int i, j, k, slot;
	vbsp_occview.num = 0;
	if (!occ || !hl2_occlusion || !hl2_occlusion->ival || r_refdef->recurse || r_refdef->capturekind || !r_refdef->useperspective)
		return;
	for (i = 0; i < occ->num; i++)
	{
		vocc_t *o = &occ->occ[i];
		const vocc_poly_t *p = &occ->polys[o->firstpoly];
		const vocc_edge_t *e = &occ->edges[o->firstedge];
		qbyte facing[VOCC_POLYS];
		float size = 0, len;
		int n = 0;
		vec4_t *plane;
		vec3_t a, b;
		if (VBSP_CullBox(o->mins, o->maxs))
			continue;
		for (j = 0; j < o->numpolys; j++)
		{
			float d = DotProduct(p[j].normal, r_refdef->vieworg) - p[j].dist;
			facing[j] = d > VOCC_FACING;
			if (facing[j])
			{
				VectorSubtract(p[j].centre, r_refdef->vieworg, a);
				len = VectorLength(a);
				size += p[j].area * d / (len*len*len);
			}
		}
		if (size < VOCC_MINSIZE)
			continue;
		if (vbsp_occview.num < VOCC_VIEW)
			slot = vbsp_occview.num;
		else
		{	//in the place of the smallest
			for (slot = 0, j = 1; j < VOCC_VIEW; j++)
				if (vbsp_occview.view[j].size < vbsp_occview.view[slot].size)
					slot = j;
			if (vbsp_occview.view[slot].size >= size)
				continue;
		}
		plane = vbsp_occview.view[slot].plane;
		for (j = 0; j < o->numpolys && n < VOCC_PLANES; j++)
			if (facing[j])
			{
				VectorNegate(p[j].normal, plane[n]);
				plane[n][3] = -p[j].dist + VOCC_BEHIND;
				n++;
			}
		for (j = 0; j < o->numedges && n < VOCC_PLANES; j++)
		{
			qboolean f0 = facing[e[j].poly[0]], f1 = e[j].poly[1] >= 0 && facing[e[j].poly[1]];
			if (f0 == f1)
				continue;
			VectorSubtract(e[j].v[0], r_refdef->vieworg, a);
			VectorSubtract(e[j].v[1], r_refdef->vieworg, b);
			CrossProduct(a, b, plane[n]);
			len = VectorLength(plane[n]);
			if (len < 0.01)
				break;	//the eye is in line with the edge
			k = e[j].poly[f0 ? 0 : 1];
			if (DotProduct(plane[n], p[k].centre) < DotProduct(plane[n], r_refdef->vieworg))
				len = -len;
			VectorScale(plane[n], 1/len, plane[n]);
			plane[n][3] = DotProduct(plane[n], r_refdef->vieworg) + VOCC_BEHIND;
			n++;
		}
		if (j < o->numedges || n == VOCC_PLANES)
			size = 0;	//hides nothing; its slot goes first
		vbsp_occview.view[slot].size = size;
		vbsp_occview.view[slot].numplanes = size ? n : 0;
		if (slot == vbsp_occview.num)
			vbsp_occview.num++;
	}
}

static qboolean VBSP_Occluded(const vec3_t eye, const vec3_t mins, const vec3_t maxs)
{
	vec3_t c, e, d;
	int i, j;
	for (j = 0; j < 3; j++)
	{
		c[j] = (maxs[j] + mins[j]) * 0.5;
		e[j] = (maxs[j] - mins[j]) * 0.5;
		d[j] = c[j] - eye[j];
	}
	if (M_PI * DotProduct(e, e) > VOCC_MAXPROP * DotProduct(d, d))
		return false;
	for (i = 0; i < vbsp_occview.num; i++)
	{
		const vec4_t *p = (const vec4_t*)vbsp_occview.view[i].plane;
		const int n = vbsp_occview.view[i].numplanes;
		for (j = 0; j < n; j++)
			if (DotProduct(p[j], c) - (fabs(p[j][0])*e[0] + fabs(p[j][1])*e[1] + fabs(p[j][2])*e[2]) < p[j][3])
				break;
		if (n && j == n)
			return true;
	}
	return false;
}
