// FTESurf Patch 2575: GL and Vulkan use the same camera, exposure and clip-space
// reprojection. Include after the backend's double-precision TAA matrix helpers.
#ifndef R_SPEEDBLUR_H
#define R_SPEEDBLUR_H
extern cvar_t r_speedblur, r_speedblur_shutter, r_speedblur_minspeed, r_speedblur_fullspeed, r_speedblur_max, r_speedblur_samples, r_speedblur_debug;
static struct
{
	double p[16], v[16];	// unjittered projection and view
	float vmdepth;
	qboolean capture, captured;
	vec3_t vel;
	float strength;
	vec3_t estvel, estorg;
	double esttime, nextprint;
	unsigned int seq;
	quint64_t map_serial, view_frame;
	qboolean estvalid;
} speedblur;

// Update even below threshold: the next frame's estimate needs this origin.
static float R_SpeedBlur_Begin(void)
{
	double dt = realtime - speedblur.esttime, lim = 16 + 8000 * dt;
	float speed, lo = r_speedblur_minspeed.value, hi = r_speedblur_fullspeed.value;
	vec3_t moved;
	int i;
	VectorSubtract(r_refdef.vieworg, speedblur.estorg, moved);
	if (!speedblur.estvalid || speedblur.map_serial != r_map_serial || dt < 0 || dt > 0.25 || DotProduct(moved, moved) > lim * lim)
		VectorClear(speedblur.estvel);	// new map, stall, teleport or clock stepped back
	else if (dt > 0)
	{
		double k = 1 - exp(-dt / 0.05);	// smooth the uneven steps between physics ticks
		for (i = 0; i < 3; i++)
			speedblur.estvel[i] += (moved[i] / dt - speedblur.estvel[i]) * k;
	}
	if (dt != 0 || !speedblur.estvalid || speedblur.map_serial != r_map_serial)
	{
		VectorCopy(r_refdef.vieworg, speedblur.estorg);
		speedblur.esttime = realtime;
	}
	speedblur.map_serial = r_map_serial;
	speedblur.estvalid = true;

	if (r_refdef.motionvel_known)
		VectorCopy(r_refdef.motionvel, speedblur.vel);
	else
		VectorCopy(speedblur.estvel, speedblur.vel);
	speed = VectorLength(speedblur.vel);
	if (r_speedblur_shutter.value <= 0)
		speedblur.strength = 0;
	else if (hi <= lo)
		speedblur.strength = (speed >= lo) ? 1 : 0;
	else
		speedblur.strength = bound(0, (speed - lo) / (hi - lo), 1);
	if (r_speedblur_debug.ival == 2 && realtime >= speedblur.nextprint)
	{
		speedblur.nextprint = realtime + 1;
		Con_Printf("speedblur: %s velocity %.0f %.0f %.0f (%.0f u/s), strength %.2f\n", r_refdef.motionvel_known ? "game" : "estimated",
			speedblur.vel[0], speedblur.vel[1], speedblur.vel[2], speed, speedblur.strength);
	}
	return speedblur.strength;
}

static void R_SpeedBlur_Capture(void)
{
	int i;
	for (i = 0; i < 16; i++)
	{
		speedblur.p[i] = r_refdef.m_projection_std[i];
		speedblur.v[i] = r_refdef.m_view[i];
	}
	speedblur.vmdepth = R_ViewmodelDepthLimit(r_refdef.m_projection_view);
	speedblur.capture = false;
	speedblur.captured = true;
}

static qboolean R_SpeedBlur_Params(unsigned int h, float matrix[16], float params[4])
{
	double vb[16], pv[16], pvb[16], inv[16], m[16];
	vec3_t d;
	int i;
	// The camera moved back by half the streak: V(X + d), so its translation gains R d.
	VectorScale(speedblur.vel, 0.5 * r_speedblur_shutter.value, d);
	memcpy(vb, speedblur.v, sizeof(vb));
	for (i = 0; i < 3; i++)
		vb[12+i] += speedblur.v[i] * d[0] + speedblur.v[4+i] * d[1] + speedblur.v[8+i] * d[2];
	R_TAA_MatMul(speedblur.p, speedblur.v, pv);
	R_TAA_MatMul(speedblur.p, vb, pvb);
	if (!R_TAA_MatInvert(pv, inv))
		return false;
	R_TAA_MatMul(pvb, inv, m);
	for (i = 0; i < 16; i++)
		matrix[i] = m[i];
	params[0] = speedblur.strength;
	params[1] = bound(0, r_speedblur_max.value, 0.5) * 0.5 * h;
	params[2] = speedblur.vmdepth;
	speedblur.seq++;
	params[3] = bound(4, r_speedblur_samples.ival, 32) + fmod(speedblur.seq * 0.6180339887, 0.999);
	return true;
}
#endif
