// P2669: shared CPU skinning for the client mesh builder and Vulkan's
// depth-only movers. No alignment requirements; do not read/write a fourth
// component in a packed vec3 or change the padding in a vecV_t.
#ifndef FTE_POSE_RIGID_H
#define FTE_POSE_RIGID_H
#if (defined(__SSE2__) || defined(_M_X64)) && !defined(SERVERONLY) && !defined(FTE_TARGET_WEB)
#define FTE_POSE_SIMD
#include <emmintrin.h>
extern cvar_t r_pose_simd;

static inline void Pose_Store3(float *v, __m128 x)
{
	_mm_storel_pi((__m64 *)(void *)v, x);
	_mm_store_ss(v+2, _mm_movehl_ps(x, x));
}

static inline __m128 Pose_Linear(__m128 x, __m128 y, __m128 z, const float *v)
{
	return _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(v[0]), x),
		_mm_mul_ps(_mm_set1_ps(v[1]), y)), _mm_mul_ps(_mm_set1_ps(v[2]), z));
}

// Keep the exact influence rules: a single bone is NOT multiplied by
// weights[0], and the first zero after it ends the packed weights.
static inline void Pose_Transform(const float *bones, int count, const boneidx_t *b, const float *w,
	const float *xyz, float *out, const float *normal, float *nout,
	const float *s, float *sout, const float *t, float *tout)
{
	int i;
	for (i = 0; i < count; i++, b += 4, w += 4, xyz += 4, out += 4)
	{
		const float *m = bones + 12*b[0];
		__m128 x = _mm_loadu_ps(m), y = _mm_loadu_ps(m+4), z = _mm_loadu_ps(m+8);
		__m128 shift = _mm_setzero_ps();
		if (w[1])
		{
			int k;
			__m128 weight = _mm_set1_ps(w[0]);
			x = _mm_mul_ps(weight, x);
			y = _mm_mul_ps(weight, y);
			z = _mm_mul_ps(weight, z);
			for (k = 1; k < 4 && w[k]; ++k)
			{
				m = bones + 12*b[k];
				weight = _mm_set1_ps(w[k]);
				x = _mm_add_ps(x, _mm_mul_ps(weight, _mm_loadu_ps(m)));
				y = _mm_add_ps(y, _mm_mul_ps(weight, _mm_loadu_ps(m+4)));
				z = _mm_add_ps(z, _mm_mul_ps(weight, _mm_loadu_ps(m+8)));
			}
		}
		if (!nout)
		{
			// Depth needs only XYZ. Multiply before transposing so each
			// lane sum below handles one output axis, with translation last.
			__m128 v = _mm_set_ps(1, xyz[2], xyz[1], xyz[0]);
			x = _mm_mul_ps(v, x);
			y = _mm_mul_ps(v, y);
			z = _mm_mul_ps(v, z);
			_MM_TRANSPOSE4_PS(x,y,z,shift);
			Pose_Store3(out, _mm_add_ps(_mm_add_ps(_mm_add_ps(x,y),z),shift));
		}
		else
		{
			_MM_TRANSPOSE4_PS(x,y,z,shift);
			Pose_Store3(out, _mm_add_ps(Pose_Linear(x,y,z,xyz),shift));
			Pose_Store3(nout + 3*i, Pose_Linear(x,y,z,normal + 3*i));
			Pose_Store3(sout + 3*i, Pose_Linear(x,y,z,s + 3*i));
			Pose_Store3(tout + 3*i, Pose_Linear(x,y,z,t + 3*i));
		}
	}
}
#endif
#endif
