#ifndef R_SUNCASCADE_H
#define R_SUNCASCADE_H

// Shared sun-volume geometry. These helpers do not choose what casts shadows
// or allocate, clear or sample an image. Atlas cells have top-origin Y; the
// backend converts both the viewport and sampling coordinates as appropriate.
#define R_SUN_MAX_CASCADES 4

static inline void R_SunCascadeCellRect(int idx, int count, int atlas, int *x, int *y, int *size)
{
	int h = atlas / 2;
	if (count <= 1)
	{
		*x = *y = 0;
		*size = atlas;
		return;
	}
	*size = h;
	*x = (idx & 1) ? h : 0;
	*y = (idx & 2) ? h : 0;
}

static inline float R_SunCascadeRadius(float outer, float ratio, int count, int cell)
{
	float radius = outer / (float)pow(ratio, (double)(count - 1 - cell));
	return radius < 16.0f ? 16.0f : radius;
}

// Snap in light space on all three axes. The texel pitch is the span of the
// orthographic box divided by the usable cell size, never the full atlas size.
static inline void R_SnapShadowOrigin(vec3_t out, const vec3_t centre, vec3_t axes[3], float radius, int size)
{
	vec3_t org;
	double scale = 2.0 * radius / size;
	int i;
	VectorCopy(centre, org);
	for (i = 0; i < 3; i++)
	{
		double dot = DotProduct_Double(org, axes[i]);
		dot /= scale;
		dot = round(dot) - dot;
		dot *= scale;
		VectorMA(org, dot, axes[i], org);
	}
	VectorCopy(org, out);
}

// This projection is in engine (GL clip) coordinates. Vulkan's regular
// vertex transform must still apply its Y inversion and Z remap exactly once.
static inline void R_SunCascadeProjection(float *proj, float radius, float halfdepth)
{
	Matrix4x4_CM_Orthographic(proj, -radius, radius, radius, -radius, -halfdepth, halfdepth);
}

#endif
