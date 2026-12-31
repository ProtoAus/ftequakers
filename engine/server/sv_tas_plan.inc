/* P1074: native-owned next-command authoring, only after a fresh TAS grant. */
static int SV_TASPlanActive(client_t *cl)
{
	tas_rewind_pool_t *p = SV_TASInputPool(cl);
	return p && p->planmode != SV_PLAN_LIVE;
}

static double SV_TASMoverAfter(const sv_tas_guide_t *g, unsigned short yaw)
{
	vec3_t velocity = {g->vx, g->vy, 0};
	return PMMover_SpeedAfter(g->who, velocity, g->ground, g->forward, g->side, g->buttons, yaw*(360/65536.f));
}

/* The caller has just prepared THIS client's effective movevars. Choose before
 * QC/journal/physics so all consumers see the same synthetic command. Future
 * QC/geometry/collision changes are not part of this observed-air objective. */
static int SV_TASPlanOverlay(client_t *cl, edict_t *e, usercmd_t *cmd)
{
	tas_rewind_pool_t *p = SV_TASInputPool(cl);
	sv_tas_input_t in;
	float friction, wishspeed, cap, tick, accel;
	unsigned short yaw;
	int side, buttons, crouched;
	const qboolean newmover = PMSRC_IS_NEW(movevars.sourceversion);
	if (!p || !p->planmode || !p->planinput.valid || p->tape.state == SV_TAPE_ACTIVE) return 0;
	in = p->planinput;
	p->planair = 0;
	if (p->planmode == 4)
	{
		sv_tas_guide_t g;
		unsigned short target;
		eval_t *base = SV_TASRewindField(e,"run_basevelocity",ev_vector);
		int ground = ((int)e->v->flags & FL_ONGROUND) != 0;
		memset(&g,0,sizeof(g));
		in.angle[YAW] = (short)p->planyaw;
		if (!e->v->fixangle && e->v->waterlevel < 2 &&
			cl->pmsrc.waterjumpremaining == 0 && !cl->pmsrc.srcladder && !cl->pmsrc.ducking &&
			!SV_TASInputField(e,"run_momlimit") && !SV_TASInputField(e,"run_momslide") &&
			in.move[2] == 0 && (!ground || (!e->v->groundentity && !(in.buttons & 1))) &&
			(!base || (base->_vector[0] == 0 && base->_vector[1] == 0 && base->_vector[2] == 0)) &&
			e->xv->gravitydir[0] == 0 && e->xv->gravitydir[1] == 0 &&
			(e->xv->gravitydir[2] == 0 || e->xv->gravitydir[2] == -1))
		{
			g.vx=e->v->velocity[0]; g.vy=e->v->velocity[1];
			g.forward=in.move[0]; g.side=in.move[1];
			buttons=PMMover_UnpackButtons(in.buttons & ~3);
			crouched=PMMover_KeysThatAct(&cl->pmsrc,ground,&g.forward,&g.side,&buttons) || (in.buttons & 2);
			buttons|=(in.buttons & 2)?BUTTON_DUCK:0;
			g.maxspeed=PMPlayer_KeySpeed(&cl->pmsrc,ground,g.forward,g.side,buttons);
			if (newmover)
			{
				g.buttons=buttons;
				g.wish=g.maxspeed;
				g.after=SV_TASMoverAfter; g.who=&cl->pmsrc;
			}
			g.ground=ground; g.ducked=cl->pmsrc.ducked; g.duckspeed=movevars.duckspeed;
			g.accel=ground?movevars.accelerate:movevars.airaccelerate;
			g.dt=SV_TASCurrentTick();
			g.sourceversion=PMSRC_PLAY(movevars.sourceversion);
			g.surface=ground?cl->pmsrc.surfacefriction:newmover?PMMover_NextAirGrip(&cl->pmsrc,e->v->velocity,crouched):
				SV_TASAirSurface(movevars.sourceversion,g.ducked,cl->pmsrc.ducking,
					crouched,e->v->velocity[2],cl->pmsrc.surfacefriction);
			g.aircap=movevars.maxairspeed>0?movevars.maxairspeed:30;
			g.friction=movevars.friction; g.stopspeed=movevars.stopspeed; g.amount=p->planamount;
			if (SV_TASStrafeUnclipped(g.vx,g.vy,e->v->velocity[2],
				g.accel*g.maxspeed*g.dt*g.surface,movevars.maxvelocity,sv_maxvelocity.value) &&
				SV_TASGuideYaw(&g,&target))
			{
				p->planyaw=SV_TASGuideSlew(p->planyaw,target,g.dt,g.amount);
				in.angle[YAW]=(short)p->planyaw;
				p->planair=ground?2:1;
			}
		}
	}
	else if (p->planmode == SV_PLAN_LEFT || p->planmode == SV_PLAN_RIGHT)
	{
		float none = 0, key = p->planmode == SV_PLAN_LEFT ? -450 : 450;
		in.angle[YAW] = (short)p->planyaw; // ground/launch follows the last authored head
		buttons = PMMover_UnpackButtons(in.buttons & ~3);
		crouched = PMMover_KeysThatAct(&cl->pmsrc,((int)e->v->flags & FL_ONGROUND) != 0,&none,&key,&buttons) || (in.buttons & 2);
		friction = newmover ? PMMover_NextAirGrip(&cl->pmsrc,e->v->velocity,crouched) : SV_TASAirSurface(movevars.sourceversion,cl->pmsrc.ducked,cl->pmsrc.ducking,
			crouched,e->v->velocity[2],cl->pmsrc.surfacefriction);
		/* Use the preset at contacts, water/ladders/slide limits and state changes.
		 * Never advertise an air optimum for a ground or collision operation. */
		if (!e->v->fixangle && !((int)e->v->flags & (FL_ONGROUND | FL_WATERJUMP)) && e->v->waterlevel < 2 &&
			cl->pmsrc.waterjumpremaining == 0 && !cl->pmsrc.srcladder && friction > 0 && cl->pmsrc.surfacefriction == friction &&
			!SV_TASInputField(e, "run_momlimit") && !SV_TASInputField(e, "run_momslide") &&
			e->xv->gravitydir[0] == 0 && e->xv->gravitydir[1] == 0 &&
			(e->xv->gravitydir[2] == 0 || e->xv->gravitydir[2] == -1))
		{
			float maxwish;
			maxwish = PMPlayer_KeySpeed(&cl->pmsrc,false,0,450,buttons|((in.buttons & 2)?BUTTON_DUCK:0));
			wishspeed = maxwish;
			if (wishspeed > 450) wishspeed = 450; // fixed full-key strength, not unbounded input
			if (!newmover)
				wishspeed *= SV_TASInputScale(movevars.sourceversion,0,cl->pmsrc.ducked,movevars.duckspeed);
			// The movement clamps again after scaling, including custom scales above 1.
			if (wishspeed > maxwish) wishspeed = maxwish;
			cap = movevars.maxairspeed > 0 ? movevars.maxairspeed : 30;
			tick = movevars.ticrate > 0 ? movevars.ticrate : SV_TAS_TICK;
			side = p->planmode == SV_PLAN_LEFT ? -1 : 1;
			accel = movevars.airaccelerate * wishspeed * tick * friction;
			if (SV_TASStrafeUnclipped(e->v->velocity[0], e->v->velocity[1], e->v->velocity[2],
				accel, movevars.maxvelocity, sv_maxvelocity.value) &&
				SV_TASStrafeYaw(e->v->velocity[0], e->v->velocity[1], wishspeed,
				movevars.airaccelerate, tick, friction, cap, side, &yaw))
			{
				in.move[0] = in.move[2] = 0;
				in.move[1] = key;	// Patch 3045: 0 for one tick when a jump took this key away, so that it acts in the next
				in.angle[YAW] = (short)yaw;
				p->planair = 1;
			}
		}
	}
	SV_TASApplyInput(e, cmd, &in);
	SV_TASTapePublish(e, p);
	return 1;
}

static void SV_TASPlanComplete(client_t *cl, edict_t *e)
{
	tas_rewind_pool_t *p = SV_TASInputPool(cl);
	if (p && p->planmode >= SV_PLAN_LEFT && SV_TASStrafeFinite(e->v->v_angle[YAW]))
	{
		p->planyaw = SV_TASPlanAngleWord(e->v->v_angle[YAW]);
		p->planpostpending = 1;
	}
}

/* PostThink/new-missile callbacks can teleport after the per-command touches.
 * Refresh only an executed assist, never a newly configured unexecuted draft. */
static void SV_TASPlanPostComplete(client_t *cl, edict_t *e)
{
	tas_rewind_pool_t *p = SV_TASInputPool(cl);
	if (p && p->planpostpending)
	{
		SV_TASPlanComplete(cl, e);
		p->planpostpending = 0;
	}
}
