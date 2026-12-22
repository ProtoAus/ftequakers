// Opaque boxes as cheap witnesses for blocked model-light rays. These are
// selected from the light BIH's own leaves, never the movement or prop tree.
// A missed candidate only costs a normal trace. Never infer that a ray is clear.
#define VBSP_LIGHTWALL_MAX 2048
struct vbsp_lightwall
{
	vec3_t lo, hi;
	int axis;
};

static qboolean VBSP_LightWallBox(struct vbsp_lightwall *wall, const q2cbrush_t *b, const model_t *world)
{
	int i, a, seen = 0;
	float depth = 0;
	if (b->numsides != 6)
		return false;
	for (i = 0; i < 6; i++)
	{
		const mplane_t *p = b->brushside[i].plane;
		for (a = 0; a < 3; a++)
			if ((p->normal[a] == 1 || p->normal[a] == -1) &&
				p->normal[(a+1)%3] == 0 && p->normal[(a+2)%3] == 0)
				break;
		if (a == 3 || p->dist != (p->normal[a] > 0 ? b->absmaxs[a] : -b->absmins[a]))
			return false;
		seen |= 1 << (2*a + (p->normal[a] > 0));
	}
	if (seen != 63)
		return false;
	for (a = 0; a < 3; a++)
	{
		float extent = b->absmaxs[a] - b->absmins[a];
		// BIH_RecursiveTrace can prune subtrees against the map bounds. A
		// brush extending past them is not evidence for that trace.
		if (!(extent >= 1 && b->absmins[a] >= -32768 && b->absmaxs[a] <= 32768 &&
			b->absmins[a] >= world->mins[a] && b->absmaxs[a] <= world->maxs[a]))
			return false;
		if (!a || extent < depth)
		{
			wall->axis = a;
			depth = extent;
		}
		wall->lo[a] = b->absmins[a] + 0.25f;
		wall->hi[a] = b->absmaxs[a] - 0.25f;
	}
	return true;
}

// Keep only large faces in the list scanned for each sample.
static qboolean VBSP_LightWallLarge(const struct vbsp_lightwall *wall)
{
	int a;
	for (a = 0; a < 3; a++)
		if (a != wall->axis && wall->hi[a] - wall->lo[a] < 511.5f)
			return false;
	return true;
}

// One candidate per axial direction. Near the corner of a room, an oblique
// ray can meet the next wall even if the perpendicular projection misses it.
// The score affects only the hit rate, never whether a ray is actually blocked.
static void VBSP_LightWallPick(const struct vbsp_lightwall *walls, int count, const vec3_t start,
	const struct vbsp_lightwall **nearby)
{
	float dist[6] = {65536,65536,65536,65536,65536,65536};
	int k;
	for (k = 0; k < count; k++)
	{
		const struct vbsp_lightwall *w = &walls[k];
		int a = w->axis, b = (a+1)%3, c = (a+2)%3, side;
		float d = (w->lo[a]+w->hi[a])*0.5f - start[a];
		float gap;
		side = 2*a + (d > 0);
		d = fabs(d);
		if (d >= dist[side])
			continue;
		gap = max(w->lo[b]-start[b], start[b]-w->hi[b]);
		gap = max(gap, max(w->lo[c]-start[c], start[c]-w->hi[c]));
		d += 2 * max(0, gap);
		if (gap <= 512 && d < dist[side])
		{
			dist[side] = d;
			nearby[side] = w;
		}
	}
}

static inline qboolean VBSP_LightWallCrosses(const struct vbsp_lightwall *w, const vec3_t start, const vec3_t end)
{
	double t, x, y;
	int a = w->axis, b, c;
	if (!((start[a] < w->lo[a] && end[a] > w->hi[a]) ||
		(start[a] > w->hi[a] && end[a] < w->lo[a])))
		return false;
	// An interior point on this exact segment, well away from grazing
	// contacts and BIH rounding. The midpoint plane is inside the brush.
	t = (0.5*((double)w->lo[a] + w->hi[a]) - start[a]) / ((double)end[a] - start[a]);
	b = (a+1)%3;
	c = (a+2)%3;
	x = start[b] + t*((double)end[b] - start[b]);
	y = start[c] + t*((double)end[c] - start[c]);
	return x > w->lo[b] && x < w->hi[b] && y > w->lo[c] && y < w->hi[c];
}

// P2605: nearby models often see the same light behind the same box.
// Index both faces of each box along its thin axis. A trace's impact plane
// suggests which box to try next time, never the answer for the next ray.
#define VBSP_LIGHTBOX_MAX 4096
struct vbsp_lightbox
{
	struct vbsp_lightwall wall;
	unsigned short next[2];
};
struct vbsp_lightindex
{
	struct vbsp_lightbox *boxes;
	int count;
	unsigned short head[2][1024];
	unsigned short hint[2048];
};

static unsigned int VBSP_LightFaceKey(int axis, float distance)
{
	return ((unsigned int)(int)distance + 317u*axis) & 1023;
}

static void VBSP_LightBoxAdd(struct vbsp_lightindex *index, const struct vbsp_lightwall *w)
{
	int a = w->axis;
	struct vbsp_lightbox *b = &index->boxes[index->count++];
	unsigned short *lo = &index->head[0][VBSP_LightFaceKey(a, w->lo[a] - 0.25f)];
	unsigned short *hi = &index->head[1][VBSP_LightFaceKey(a, w->hi[a] + 0.25f)];
	b->wall = *w;
	b->next[0] = *lo;
	b->next[1] = *hi;
	*lo = *hi = index->count;
}

static void VBSP_LightBoxLearn(struct vbsp_lightindex *index, int light, const vec3_t start,
	const vec3_t end, const vec3_t normal, float dist)
{
	int a, side, n;
	unsigned short id;
	if (!(dist >= -32768 && dist <= 32768))
		return;
	for (a = 0; a < 3; a++)
		if (normal[a] == 1 || normal[a] == -1)
			break;
	if (a == 3)
		return;
	side = normal[a] > 0;
	id = index->head[side][VBSP_LightFaceKey(a, side ? dist : -dist)];
	for (n = 0; id && n < 16; n++)
	{
		const struct vbsp_lightbox *b = &index->boxes[id-1];
		if (VBSP_LightWallCrosses(&b->wall, start, end))
		{
			index->hint[light & 2047] = id;
			break;
		}
		id = b->next[side];
	}
}

// P2598: the nearest wall in a direction may end short of a whole bank
// of lights. For this sample only, remember up to four other boxes found
// across actual rays. Recheck the full segment, never reuse a hit result.
struct vbsp_lightwall_search
{
	const struct vbsp_lightwall *nearby[6], *extra[4];
	int numextra, misses;
};

static qboolean VBSP_LightWallBlocked(struct vbsp_lightwall_search *s, const vec3_t start, const vec3_t end,
	const struct vbsp_lightwall *walls, int count, const struct vbsp_lightindex *index, int light)
{
	int a;
	for (a = 0; a < 3; a++)
		if (!(start[a] >= -32768 && start[a] <= 32768 && end[a] >= -32768 && end[a] <= 32768))
			return false;
	if (index && index->hint[light & 2047] &&
		VBSP_LightWallCrosses(&index->boxes[index->hint[light & 2047]-1].wall, start, end))
		return true;
	for (a = 0; a < 3; a++)
	{
		const struct vbsp_lightwall *w = s->nearby[2*a + (end[a] > start[a])];
		if (w && VBSP_LightWallCrosses(w, start, end))
			return true;
	}
	for (a = 0; a < s->numextra; a++)
		if (VBSP_LightWallCrosses(s->extra[a], start, end))
			return true;
	// Sample every eighth miss. Stop after two fruitless scans: on open
	// maps, repeatedly looking for another box can cost more than tracing.
	if (s->numextra < 4 && s->misses < 8*(s->numextra+2) && !(++s->misses % 8))
		for (a = 0; a < count; a++)
			if (VBSP_LightWallCrosses(&walls[a], start, end))
			{
				s->extra[s->numextra++] = &walls[a];
				return true;
			}
	return false;
}
