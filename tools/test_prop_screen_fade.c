/* Run: cc -std=c99 -Wall -Wextra -Werror tools/test_prop_screen_fade.c -lm -o /tmp/test_prop_screen_fade && /tmp/test_prop_screen_fade */
#include <assert.h>
#include <stdio.h>
#include "../plugins/hl2/prop_screen_fade.h"

static const float identity[3][3] = {{1,0,0},{0,1,0},{0,0,1}};
static const float rotated[3][3] = {{0,1,0},{-1,0,0},{0,0,1}};
static const float mins[3] = {-1,0,0}, maxs[3] = {1,0,0};
static const float zero[3] = {0,0,0};
static int checks;
static void near(float got, float expected)
{
	checks++;
	assert(isfinite(got));
	assert(fabsf(got - expected) < 0.0001f);
}
static float at(float distance, float projection, int width, float start, float end)
{
	float eye[3] = {distance,0,0};
	return VBSP_PropScreenFade(mins,maxs,zero,identity,1,eye,projection,width,start,end);
}
/* Small input fixture, not a BSP/runtime imitation: the exact loader policy,
 * view dispatch and submission helpers used by mod_vbsp.c run below. */
static void dispatch_checks(void)
{
	float view[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, -100,0,0,1};
	float projection[16] = {1,0,0,0, 0,1,0,0, 0,0,-1,-1, 0,0,-1,0};
	float logical_eye[3] = {10000,0,0};
	float faded, alpha;
	vbsp_prop_fade_t fade;
	enum vbsp_prop_fade_cull cull;
	unsigned int flags;
	int perspective = 1;
	const float *bounds_min = mins, *bounds_max = maxs;
	const float off_min[3] = {9,0,0}, off_max[3] = {11,0,0};
	const float off_origin[3] = {100,200,300};
	float global = 0;
#define EVALUATE() VBSP_PropFadeEvaluate(fade, zero, identity, 1, bounds_min, bounds_max, logical_eye, view, projection, 2800, perspective, global, &faded)
#define CULL(expected) do { cull = EVALUATE(); assert(cull == (expected)); checks++; } while (0)
	/* Both 0x20 and 0x21 use pixels, regardless of the very distant logical eye.
	 * Near rendered-eye distance is 100, so opacity is 0.5, not fully culled. */
	for (flags = 0x20; flags <= 0x21; flags++)
	{
		fade = VBSP_PropFadeLoad(flags,32,24);
		assert(fade.screen && fade.start == 32 && fade.end == 24);
		checks++;
		near(VBSP_PropFadeWorldLimit(fade, 0), 0);
		near(VBSP_PropFadeWorldLimit(fade, 1), 0);
		CULL(VBSP_PROP_KEEP);
		near(faded,0.5f);
		alpha = 0.8f;
		/* Submission preserves unrelated flags and authored alpha. */
		assert(VBSP_PropFadeApply(faded,0,&alpha,8,32) == (8|32));
		checks++;
		near(alpha,0.4f);
		alpha = 0.8f;
		assert(VBSP_PropFadeApply(faded,1,&alpha,8,32) == 8);
		checks++;
		near(alpha,0.8f);
	}
	/* Rendered eye inside sphere, logical eye outside; then vice versa. */
	view[12] = 0;
	CULL(VBSP_PROP_KEEP); near(faded,0);
	logical_eye[0] = 0; view[12] = -1000;
	CULL(VBSP_PROP_FADED); near(faded,1);
	/* Rotated world-to-eye matrix: eye=(0,100,0), NOT translation=(100,0,0).
	 * Shifted bounds at y=100 put the camera inside the transformed sphere. */
	{
		const float rview[16] = {0,1,0,0, -1,0,0,0, 0,0,1,0, 100,0,0,1};
		const float at_eye[3] = {0,100,0};
		cull = VBSP_PropFadeEvaluate(fade,at_eye,identity,1,mins,maxs,
			logical_eye,rview,projection,2800,1,0,&faded);
		assert(cull == VBSP_PROP_KEEP); checks++; near(faded,0);
	}
	/* Orthographic is explicitly fail-open and distance-invariant. */
	perspective = 0; projection[0] = 0.01f; projection[11] = 0; projection[15] = 1;
	CULL(VBSP_PROP_KEEP); near(faded,0);
	view[12] = -10000;
	CULL(VBSP_PROP_KEEP); near(faded,0);
	perspective = 1; projection[0] = 1; projection[11] = -1; projection[15] = 0; view[12] = -100;
	/* Async bounds missing: keep until caller's existing load path. */
	bounds_min = bounds_max = NULL;
	CULL(VBSP_PROP_KEEP); near(faded,0);
	bounds_min = mins; bounds_max = maxs;
	/* Unflagged reversed pair retains distance normalization and logical eye.
	 * Active rendered eye is 100 away, but logical eye is 28 away. */
	fade = VBSP_PropFadeLoad(0,32,24);
	assert(!fade.screen && fade.start == 24 && fade.end == 32); checks++;
	near(VBSP_PropFadeWorldLimit(fade, 1), 32);
	logical_eye[0] = 28; global = 1;
	CULL(VBSP_PROP_KEEP); near(faded,0.5f);
	logical_eye[0] = 20;
	CULL(VBSP_PROP_KEEP); near(faded,0);
	logical_eye[0] = 32;
	CULL(VBSP_PROP_KEEP); near(faded,1);
	alpha = 0.8f;
	assert(VBSP_PropFadeApply(faded,0,&alpha,8,32) == (8|32)); checks++;
	near(alpha,0);
	logical_eye[0] = 33;
	CULL(VBSP_PROP_FADED);
	/* Ordinary equal range: finite opaque at boundary, culled beyond it. */
	fade = VBSP_PropFadeLoad(0,28,28); logical_eye[0] = 28;
	CULL(VBSP_PROP_KEEP); near(faded,0);
	alpha = 0.8f;
	assert(VBSP_PropFadeApply(faded,0,&alpha,8,32) == 8); checks++;
	near(alpha,0.8f);
	logical_eye[0] = 29;
	CULL(VBSP_PROP_FADED);
	/* Nonpositive authored max disables either mode; only then can global
	 * distance apply. No setting alters the author's own positive fade. */
	for (flags = 0; flags <= 0x20; flags += 0x20)
	{
		fade = VBSP_PropFadeLoad(flags,32,0); global = 0;
		CULL(VBSP_PROP_KEEP); near(faded,0);
		global = 28;
		near(VBSP_PropFadeWorldLimit(fade, global), 28);
		CULL(VBSP_PROP_DISTANCE);
		logical_eye[0] = 28;
		CULL(VBSP_PROP_KEEP); near(faded,0);
		logical_eye[0] = 29; fade = VBSP_PropFadeLoad(flags,32,-1);
		CULL(VBSP_PROP_DISTANCE);
		global = -1;
		CULL(VBSP_PROP_KEEP); near(faded,0);
	}
	/* Off-origin midpoint is scaled AND rotated, not just its radius:
	 * centre=(100,220,300), radius=2, eye=(100,420,300): diameter 28. */
	view[12] = -100; view[13] = -420; view[14] = -300;
	fade = VBSP_PropFadeLoad(0x21,32,24);
	cull = VBSP_PropFadeEvaluate(fade,off_origin,rotated,2,off_min,off_max,
		logical_eye,view,projection,2800,1,0,&faded);
	assert(cull == VBSP_PROP_KEEP); checks++; near(faded,0.5f);
#undef CULL
#undef EVALUATE
}

int main(void)
{
	const float shifted_min[3] = {9,0,0}, shifted_max[3] = {11,0,0};
	const float origin[3] = {100,200,300}, eye[3] = {100,310,300};
	const float scaled_eye[3] = {0,200,0};
	const float degenerate[3] = {1,1,1};
	/* Diameter 28 pixels, regardless of threshold ordering. */
	near(at(100,1,2800,32,24),0.5f);
	near(at(100,1,2800,24,32),0.5f);
	near(at(100,1,3200,32,24),0);
	near(at(100,1,2400,32,24),1);
	near(at(100,1,2000,32,24),1);
	/* Equal thresholds define a step; no divide by zero. */
	near(at(100,1,2800,28,28),1);
	near(at(100,1,2801,28,28),0);
	/* Narrower FOV / larger target preserve small geometry longer. */
	near(at(100,2,2800,32,24),0);
	near(at(100,0.5f,2800,32,24),1);
	near(at(100,1,5600,32,24),0);
	near(at(100,-1,2800,32,24),0.5f);
	/* Distinct active main and sky view inputs, not cached main-view values. */
	near(at(1000,1,2800,32,24),1);
	near(at(10,1,2800,32,24),0);
	/* Camera in/on sphere is fully visible, even for huge thresholds. */
	near(at(0,1,2800,32000,24000),0);
	near(at(1,1,2800,32000,24000),0);
	/* Bounds centre translated, then rotated: centre=(100,210,300), radius=1. */
	near(VBSP_PropScreenFade(shifted_min,shifted_max,origin,rotated,1,eye,1,2800,32,24),0.5f);
	/* Uniform source scale doubles both radius and bounds-centre offset. */
	near(VBSP_PropScreenFade(mins,maxs,zero,identity,2,scaled_eye,1,2800,32,24),0.5f);
	/* Invalid view/bounds fail open, never use authored pixels as world units. */
	near(at(100,0,2800,32,24),0);
	near(at(100,NAN,2800,32,24),0);
	near(at(100,1,0,32,24),0);
	near(at(100,1,-1,32,24),0);
	near(at(INFINITY,1,2800,32,24),0);
	near(at(100,1,2800,NAN,24),0);
	near(VBSP_PropScreenFade(degenerate,degenerate,zero,identity,1,eye,1,2800,32,24),0);
	near(VBSP_PropScreenFade(mins,maxs,zero,identity,0,eye,1,2800,32,24),0);
	dispatch_checks();
	printf("prop_screen_fade: %d production-helper checks passed\n",checks);
	return 0;
}
