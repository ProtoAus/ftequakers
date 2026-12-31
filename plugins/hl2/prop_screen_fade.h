/* Independent projected-sphere approximation for STATIC_PROP_SCREEN_SPACE_FADE.
 * This is not a copy of Source's renderer. Thresholds are pixel diameters;
 * larger objects are opaque. Keep geometry in the active view's world units
 * (including a 3D sky view), not the main camera's coordinate system.
 */
#ifndef HL2_PROP_SCREEN_FADE_H
#define HL2_PROP_SCREEN_FADE_H

#include <math.h>

/* STATIC_PROP_SCREEN_SPACE_FADE = 0x20 in the map file. The fade flag (0x1) is
 * a runtime-computed Source flag, not an additional enable gate here. */
typedef struct
{
	float start, end;
	int screen;
} vbsp_prop_fade_t;

static inline vbsp_prop_fade_t VBSP_PropFadeLoad(unsigned int flags, float start, float end)
{
	vbsp_prop_fade_t fade = {start, end, !!(flags & 0x20)};
	/* Patch 1800: normalize reversed world ranges, not pixel ranges. */
	if (!fade.screen && start > end && end > 0)
	{
		fade.start = end;
		fade.end = start;
	}
	return fade;
}

/* Returns the faded fraction, matching the static-prop submission path's 1-d.
 * A sphere about the bounds midpoint avoids treating a distant model origin as
 * its visual centre. The half-diagonal encloses the box under rigid rotation.
 * Invalid inputs fail open; they must never become world-distance thresholds.
 */
static inline float VBSP_PropScreenFade(const float mins[3], const float maxs[3],
	const float origin[3], const float axis[3][3], float scale,
	const float eye[3], float projection_x, int pixelwidth,
	float fade_start, float fade_end)
{
	double radius2 = 0, distance2 = 0, centre[3], local[3];
	double diameter, opaque, invisible;
	int a, b;
	if (pixelwidth <= 0 || !isfinite(projection_x) || projection_x == 0 ||
		!isfinite(scale) || scale <= 0 || !isfinite(fade_start) || !isfinite(fade_end))
		return 0;
	for (a = 0; a < 3; a++)
	{
		double half = ((double)maxs[a] - mins[a]) * 0.5 * scale;
		if (!isfinite(half) || half < 0)
			return 0;
		local[a] = ((double)mins[a] + maxs[a]) * 0.5 * scale;
		radius2 += half * half;
	}
	for (a = 0; a < 3; a++)
	{
		centre[a] = origin[a];
		for (b = 0; b < 3; b++)
			centre[a] += local[b] * axis[b][a];
		distance2 += (centre[a] - eye[a]) * (centre[a] - eye[a]);
	}
	if (!isfinite(radius2) || !isfinite(distance2) || radius2 <= 0 || distance2 <= radius2)
		return 0; /* Inside/touching the sphere: never size-cull near geometry. */
	/* Perspective small-angle diameter. abs handles flipped projections. The
	 * active viewport/projection makes resolution and FOV changes immediate.
	 */
	diameter = pixelwidth * fabs((double)projection_x) * sqrt(radius2 / distance2);
	opaque = fmax(fade_start, fade_end);
	invisible = fmin(fade_start, fade_end);
	if (diameter > opaque)
		return 0;
	if (diameter <= invisible || opaque == invisible)
		return 1;
	return (float)((opaque - diameter) / (opaque - invisible));
}

/* m_view is the active column-major rigid world-to-eye transform. Its
 * translation is -R*eye, so the rendered eye is -transpose(R)*translation.
 * Logical vieworg can differ in stereo/VR and eyeoffset views.
 * Orthographic views deliberately fail open: perspective size fading must
 * not invent a distance-dependent fade for a distance-invariant projection.
 */
static inline float VBSP_PropScreenFadeView(const float mins[3], const float maxs[3],
	const float origin[3], const float axis[3][3], float scale,
	const float view[16], const float projection[16], int pixelwidth,
	int perspective, float start, float end)
{
	float eye[3];
	int a;
	if (!perspective || !view || !projection)
		return 0;
	for (a = 0; a < 3; a++)
		eye[a] = -(view[a*4] * view[12] + view[a*4+1] * view[13] + view[a*4+2] * view[14]);
	return VBSP_PropScreenFade(mins, maxs, origin, axis, scale,
		eye, projection[0], pixelwidth, start, end);
}

/* A positive screen-space threshold is view-dependent, so it contributes no
 * world-distance cutoff. The candidate cache may outlive changes to the FOV. */
static inline float VBSP_PropFadeWorldLimit(vbsp_prop_fade_t fade, float global_distance)
{
	if (fade.end > 0)
		return fade.screen ? 0 : fade.end;
	return global_distance;
}

enum vbsp_prop_fade_cull { VBSP_PROP_KEEP, VBSP_PROP_FADED, VBSP_PROP_DISTANCE };

/* Policy shared with PrepareFrame. A NULL bounds pair means the asynchronous
 * model load has not finished: screen size fails open, then the caller's
 * existing NOTLOADED path requests the model. Ordinary fades retain logical
 * vieworg and the historical positive-max / global-distance policy.
 * Patch 990: nonpositive authored max (including VBSP++ -1) means no fade.
 * Patch 193: hl2_propdist is an opt-in cap only where the author supplied no
 * positive maximum; its default zero never imposes a global draw limit.
 */
static inline enum vbsp_prop_fade_cull VBSP_PropFadeEvaluate(vbsp_prop_fade_t fade,
	const float origin[3], const float axis[3][3], float scale,
	const float *mins, const float *maxs, const float logical_eye[3],
	const float view[16], const float projection[16], int pixelwidth,
	int perspective, float global_distance, float *faded)
{
	float delta[3], distance, limit;
	int a;
	*faded = 0;
	if (fade.end > 0 && fade.screen)
	{
		if (mins && maxs)
			*faded = VBSP_PropScreenFadeView(mins, maxs, origin, axis, scale,
				view, projection, pixelwidth, perspective, fade.start, fade.end);
		return *faded >= 1 ? VBSP_PROP_FADED : VBSP_PROP_KEEP;
	}
	limit = VBSP_PropFadeWorldLimit(fade, global_distance);
	if (!(limit > 0))
		return VBSP_PROP_KEEP;
	for (a = 0; a < 3; a++)
		delta[a] = logical_eye[a] - origin[a];
	distance = sqrt(delta[0]*delta[0] + delta[1]*delta[1] + delta[2]*delta[2]);
	if (distance > limit)
		return fade.end > 0 ? VBSP_PROP_FADED : VBSP_PROP_DISTANCE;
	if (fade.end > 0)
	{
		/* Equal ordinary thresholds: keep at the boundary, cull past it. */
		if (fade.end != fade.start)
		{
			*faded = (distance - fade.start) / (fade.end - fade.start);
			if (*faded < 0)
				*faded = 0;
		}
	}
	return VBSP_PROP_KEEP;
}

/* Keep the submitted alpha and translucency decision coupled. Shadow-only
 * instances stay opaque, as before, for the existing depth-pass policy. */
static inline int VBSP_PropFadeApply(float faded, int shadowonly,
	float *alpha, int flags, int translucent_flag)
{
	if (faded && !shadowonly)
	{
		*alpha *= 1 - faded;
		flags |= translucent_flag;
	}
	return flags;
}

#endif
