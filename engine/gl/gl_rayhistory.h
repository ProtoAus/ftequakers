/* P2664: optional temporal material rays. Included by gl_raytrace.h.
 * Two standalone SSBOs, never the scene colour: water may transmit AND
 * reflect in a single draw. No CPU readback, no dependency on r_taa. */
extern cvar_t r_raytrace_temporal, r_raytrace_history, r_raytrace_cone, r_raytrace_motion, r_raytrace_temporal_debug;

#define RAY_SSBO 0x90D2 // GL_SHADER_STORAGE_BUFFER
static struct
{
	void (APIENTRY *bind)(GLenum, GLuint, GLuint);
	void (APIENTRY *barrier)(GLbitfield);
	void (APIENTRY *clear)(GLenum, GLenum, GLenum, GLenum, const void *);
	void (APIENTRY *query)(GLenum, GLenum, GLint *);
} rayapi;

void GLR_InitRayHistoryAPI(void *(*getproc)(char *name))
{
	memset(&rayapi, 0, sizeof(rayapi));
	if (!gl_config.gles && gl_config.glversion >= 4.3f && gl_config.maxglslversion >= 430)
	{
		rayapi.bind = (void *)getproc("glBindBufferBase");
		rayapi.barrier = (void *)getproc("glMemoryBarrier");
		rayapi.clear = (void *)getproc("glClearBufferData");
		rayapi.query = (void *)getproc("glGetBufferParameteriv");
	}
}

static struct
{
	GLuint buffer[2];
	int width, height, sequence, mode;
	quint64_t frame;
	qboolean active, failed;
	vec4_t camera[5], mist, fog, options;
	float sky;
} rayhistory;

qboolean GLR_RayHistoryActive(void)
{
	return rayhistory.active;
}

static void Ray_HistoryEnd(void)
{
	if (!rayhistory.active)
		return;
	// Both previous-frame readers and all current-frame writers must finish
	// before their roles swap. These are the renderer's only SSBO bindings.
	rayapi.barrier(0x2000); // GL_SHADER_STORAGE_BARRIER_BIT
	rayapi.bind(RAY_SSBO, 0, 0);
	rayapi.bind(RAY_SSBO, 1, 0);
	rayhistory.active = false;
}

static void Ray_HistoryRelease(void)
{
	Ray_HistoryEnd();
	if (rayhistory.buffer[0] || rayhistory.buffer[1])
		qglDeleteBuffersARB(2, rayhistory.buffer);
	memset(&rayhistory, 0, sizeof(rayhistory));
}

static qboolean Ray_HistoryAllocate(int w, int h)
{
	// RayRecord: five 32-bit scalars in std430, one slot per ray type.
	quint64_t bytes = (quint64_t)w*h*2*5*4;
	GLint limit = 0, blocks = 0;
	int i;
	if (!rayapi.bind || !rayapi.barrier || !rayapi.clear || !rayapi.query ||
		!qglGenBuffersARB || !qglDeleteBuffersARB || !qglBindBufferARB || !qglBufferDataARB)
		return false;
	qglGetIntegerv(0x90DE, &limit); // GL_MAX_SHADER_STORAGE_BLOCK_SIZE
	qglGetIntegerv(0x90DA, &blocks); // GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS
	if (blocks < 2 || limit <= 0 || bytes > (unsigned)limit || bytes > 256u*1024*1024)
		return false;
	qglGenBuffersARB(2, rayhistory.buffer);
	for (i = 0; i < 2; i++)
	{
		GLint size = 0;
		if (!rayhistory.buffer[i])
			return false;
		qglBindBufferARB(RAY_SSBO, rayhistory.buffer[i]);
		qglBufferDataARB(RAY_SSBO, (GLsizei)bytes, NULL, GL_DYNAMIC_COPY_ARB);
		rayapi.query(RAY_SSBO, GL_BUFFER_SIZE_ARB, &size);
		if (size != (GLint)bytes)
		{
			qglBindBufferARB(RAY_SSBO, 0);
			return false;
		}
		// Initialize the stamps too. Zero is never a valid frame.
		rayapi.clear(RAY_SSBO, 0x8236, 0x8D94, GL_UNSIGNED_INT, NULL); // R32UI, RED_INTEGER
		qglBindBufferARB(RAY_SSBO, 0);
	}
	Con_Printf("r_raytrace: temporal history %ix%i, %.1f MiB\n", w, h, bytes/(512.0*1024.0));
	return true;
}

// -1: bypass, 0: reset, 2: half, 4: quarter. Direction and surface agreement further
// increase the actual ray rate per pixel, especially on moving water.
static int Ray_HistoryPeriod(int mode)
{
	vec3_t delta;
	float move, facing, roll, speed = bound(0, r_raytrace_motion.value, 64);
	if (!rayhistory.sequence || rayhistory.frame+1 != scr_frame_serial)
		return 0;
	VectorSubtract(rays.camera[0], rayhistory.camera[0], delta);
	move = DotProduct(delta, delta);
	facing = DotProduct(rays.camera[3], rayhistory.camera[3]);
	VectorSubtract(rays.camera[1], rayhistory.camera[1], delta);
	roll = DotProduct(delta, delta);
	// With fast translation nearly every lane retraces, so even a two-phase
	// schedule can cost more than the ordinary shader. Skip both SSBOs.
	if ((speed > 0 && move > speed*speed) || move > 64*64 || facing < 0.985f || roll > 0.04f)
		return -1;
	if (rayhistory.mode != mode || rayhistory.camera[4][1] != rays.camera[4][1] ||
		rayhistory.camera[4][2] != rays.camera[4][2] || rayhistory.options[0] != rays.camera[11][0] ||
		rayhistory.sky != rays.camera[29][3] || memcmp(rayhistory.fog, rays.camera[10], sizeof(vec4_t)) ||
		memcmp(rayhistory.mist, rays.camera[9], sizeof(vec4_t)) ||
		fabs(rayhistory.camera[4][3]-rays.camera[4][3]) > 0.02f*max(0.01f, rays.camera[4][3]))
		return 0;
	if (move > 4*4 || facing < 0.9999f || roll > 0.0004f)
		return 2;
	return 1 << mode;
}

static void Ray_HistoryBegin(void)
{
	int i, period, mode = bound(0, r_raytrace_temporal.ival, 2);
	int w = r_refdef.pxrect.width, h = r_refdef.pxrect.height;
	if (!mode || w <= 0 || h <= 0 || r_refdef.pxrect.x || r_refdef.pxrect.maxheight-h-r_refdef.pxrect.y)
		return;
	// Retire before a float frame tag can repeat. Remember allocation failures
	// for this resolution rather than retrying out of memory every frame.
	if (w != rayhistory.width || h != rayhistory.height || rayhistory.sequence >= 0xffffff)
	{
		Ray_HistoryRelease();
		if (!Ray_HistoryAllocate(w,h))
		{
			Ray_HistoryRelease();
			rayhistory.failed = true;
			Con_Printf(CON_WARNING "r_raytrace: temporal history unavailable at %ix%i; tracing full resolution\n", w, h);
		}
		rayhistory.width = w;
		rayhistory.height = h;
	}
	if (rayhistory.failed)
		return;
	period = Ray_HistoryPeriod(mode);
	if (period < 0 && !r_raytrace_temporal_debug.ival)
	{
		// Track the camera, but invalidate the last written frame. The first
		// slow frame must populate a fresh page before permitting reuse.
		memcpy(rayhistory.camera, rays.camera, sizeof(rayhistory.camera));
		rayhistory.frame = scr_frame_serial;
		rayhistory.mode = 0;
		return;
	}
	rays.camera[191][0] = w;
	rays.camera[191][1] = h;
	rays.camera[191][2] = rayhistory.sequence+1;
	rays.camera[191][3] = max(period, 0); // debug keeps writing to show fresh rays in red
	// Invert viewVector: stored right/up already include reciprocal focal
	// length. Preserve both projection offsets (including actual TAA jitter).
	memcpy(rays.camera+192, rayhistory.camera, 4*sizeof(vec4_t));
	for (i = 193; i <= 194; i++)
	{
		float scale = 1.0f/max(1e-12f, DotProduct(rays.camera[i], rays.camera[i]));
		VectorScale(rays.camera[i], scale, rays.camera[i]);
	}
	rays.camera[196][0] = bound(0, r_raytrace_history.value, 0.75f);
	rays.camera[196][1] = cos(bound(0.05f, r_raytrace_cone.value, 2.0f)*(M_PI/180.0));
	rays.camera[196][2] = r_raytrace_temporal_debug.ival != 0;
	memcpy(rayhistory.camera, rays.camera, sizeof(rayhistory.camera));
	memcpy(rayhistory.mist, rays.camera[9], sizeof(vec4_t));
	memcpy(rayhistory.fog, rays.camera[10], sizeof(vec4_t));
	rayhistory.options[0] = rays.camera[11][0];
	rayhistory.sky = rays.camera[29][3];
	rayhistory.frame = scr_frame_serial;
	rayhistory.mode = mode;
	rayapi.bind(RAY_SSBO, 0, rayhistory.buffer[rayhistory.sequence & 1]);
	rayapi.bind(RAY_SSBO, 1, rayhistory.buffer[++rayhistory.sequence & 1]);
	rayhistory.active = true;
}
