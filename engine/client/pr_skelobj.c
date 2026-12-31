/*
Copyright (C) 2011 Id Software, Inc.

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

*/
/*
this file deals with qc builtins to apply custom skeletal blending (skeletal objects extension), as well as the logic required to perform realtime ragdoll, if I ever implement that.
*/

/*
skeletal objects are just a set of bone poses.
they are separate from the entity they are attached to, and must be created/destroyed separately.
typically the bones are all stored relative to their parent.
qc must use skel_build to copy animation data from the file format into the skeletal object for rendering, but can build different bones using different animations or can override explicit bones.

ragdoll file is a description of the joints in the ragdoll.
a skeletal object, built from a doll instead of a model, has a series of physics objects created at key points (ie: not face).
these objects are absolute
qc must build the skeletal object still, which fills the skeletal object from the physics objects instead of animation data, for bones that have solid objects.
*/

#include "quakedef.h"

#if defined(RAGDOLL) || defined(SKELETALOBJECTS)

#include "pr_common.h"
#include "com_mesh.h"

//nettest warp fix (Patch 43): renormalize a blended bone matrix (defined in com_mesh.c).
//skel_build below fills the QC skeleton via a different blend path than the renderer, so it
//needs the same cleanup or the frame-blend scale compounds down the chain (head/root -> inf).
void Alias_RenormalizeBoneMatrix(float *m);
extern cvar_t r_skel_blendnormalize;
extern cvar_t r_showragdoll;	//nettest: force-draw ragdoll bodies+joint anchors regardless of the .doll draw flags

#define MAX_SKEL_OBJECTS 1024

#ifdef RAGDOLL
/*this is the description of the ragdoll, it is how the doll flops around*/
typedef struct doll_s
{
	char *name;
	int uses;
	model_t *model;
	struct doll_s *next;

	qboolean drawn:1;
	qboolean spawnatref:1;	//nettest: instanciate the ragdoll AT the reference pose (skip the re-pose to the entity's current anim) so bodies coincide with their joint anchors => no initial joint-yank collapse.
	qboolean spawnatcur:1;	//nettest: instanciate the ragdoll AT the entity's CURRENT skeleton pose (the death pose cloned in via skel_copybones) - bake bodies+joints there so anchors coincide (no yank) AND the doll starts in that pose.  Joint axes are rotated by the bone's ref->current delta so they stay correct off the reference pose.
	int refanim; //-1 for skining pose. otherwise the first pose of the specified anim. probaly 0.
	float refanimtime; //usually just 0
	int numdefaultanimated;
	int numbodies;
	int numjoints;
	int numbones;
	rbebodyinfo_t *body;
	rbejointinfo_t *joint;
	struct
	{
		//easy lookup table for bone->body.
		//most of these will be -1, which means 'import from animation object'
		int bodyidx;
	} *bone;
} doll_t;

typedef struct
{
	rbebody_t odebody;

//	int ownerent;	/*multiple of 12*/
//	int flags;

//	float moment[12];
	float animstrength;
	float animmatrix[12];
	float previous[12];
	qboolean previous_valid;
#ifdef STATIC_BOX3D
	qboolean submerged;
	float drydamping;
#endif
} body_t;
#endif

/*this is the skeletal object*/
typedef struct skelobject_s
{
	int inuse;

	int modelindex; //for vid_restarts
	model_t *model;
	world_t *world; /*be it ssqc or csqc*/
	skeltype_t type;

	unsigned int numbones;
	float *bonematrix;

#ifdef RAGDOLL
	int numanimated;
	qboolean interpolate;
	float ragscale; // latched at instantiation; bones stay in unscaled model units
	struct skelobject_s *animsource;
	unsigned int numbodies;
	body_t *body;
	int numjoints;
	rbejoint_t *joint;
	doll_t *doll;
	wedict_t *entity;	//only valid for dolls.
	qboolean frozen;	//FTESurf Patch 2281: "freeze" made every body static; nothing to capture
#ifdef STATIC_BOX3D
	qboolean water;
	rbebody_t impactwall;	// Optional static contact patch, not a bone or part of interpolation.
#endif
#endif
} skelobject_t;

#if defined(RAGDOLL) && defined(HAVE_CLIENT) && defined(CSQC_DAT)
//FTESurf Patch 2281: the client world's ragdoll steps may be running on a worker thread (pr_csqc.c).
static void rag_join(world_t *world)
{
	extern world_t csqc_world;
	extern void CSQC_RagJoin(void);
	if (world == &csqc_world)
		CSQC_RagJoin();
}
#elif defined(RAGDOLL)
#define rag_join(world)
#endif

#ifdef RAGDOLL
static doll_t *dolllist;
#endif
static skelobject_t skelobjects[MAX_SKEL_OBJECTS];
static int numskelobjectsused;

//copes with src==dst to convert rel->abs
static void skel_copy_toabs(skelobject_t *skelobjdst, skelobject_t *skelobjsrc, int startbone, int endbone)
{
	int maxbones;
	galiasbone_t *boneinfo = Mod_GetBoneInfo(skelobjsrc->model, &maxbones);
	if (!boneinfo)
		return;
	endbone = min(endbone, maxbones);
	if (skelobjsrc->type == SKEL_ABSOLUTE)
	{
		if (skelobjsrc != skelobjdst)
		{
			while(startbone < endbone)
			{
				Vector4Copy(skelobjsrc->bonematrix+12*startbone+0, skelobjdst->bonematrix+12*startbone+0);
				Vector4Copy(skelobjsrc->bonematrix+12*startbone+4, skelobjdst->bonematrix+12*startbone+4);
				Vector4Copy(skelobjsrc->bonematrix+12*startbone+8, skelobjdst->bonematrix+12*startbone+8);
				startbone++;
			}
		}
	}
	else
	{
		if (skelobjsrc != skelobjdst)
		{
			while(startbone < endbone)
			{
				if (boneinfo[startbone].parent >= 0)
				{
					Matrix3x4_Multiply(skelobjsrc->bonematrix+12*startbone, skelobjdst->bonematrix+12*boneinfo[startbone].parent, skelobjdst->bonematrix+12*startbone);
				}
				else
				{
					Vector4Copy(skelobjsrc->bonematrix+12*startbone+0, skelobjdst->bonematrix+12*startbone+0);
					Vector4Copy(skelobjsrc->bonematrix+12*startbone+4, skelobjdst->bonematrix+12*startbone+4);
					Vector4Copy(skelobjsrc->bonematrix+12*startbone+8, skelobjdst->bonematrix+12*startbone+8);
				}
				startbone++;
			}
		}
		else
		{
			float tmpmat[12];
			while(startbone < endbone)
			{
				if (boneinfo[startbone].parent >= 0)
				{
					Matrix3x4_Multiply(skelobjsrc->bonematrix+12*startbone, skelobjdst->bonematrix+12*boneinfo[startbone].parent, tmpmat);
					memcpy(skelobjdst->bonematrix+12*startbone, tmpmat, sizeof(tmpmat));
				}
				startbone++;
			}
		}
	}

	skelobjdst->type = SKEL_ABSOLUTE;
}
static void bonemat_fromidentity(float *out)
{
	out[0] = 1;
	out[1] = 0;
	out[2] = 0;
	out[3] = 0;

	out[4] = 0;
	out[5] = 1;
	out[6] = 0;
	out[7] = 0;

	out[8] = 0;
	out[9] = 0;
	out[10] = 1;
	out[11] = 0;
}
static void bonemat_fromqcvectors(float *out, const pvec_t vx[3], const pvec_t vy[3], const pvec_t vz[3], const pvec_t t[3])
{
	out[0] = vx[0];
	out[1] = -vy[0];
	out[2] = vz[0];
	out[3] = t[0];
	out[4] = vx[1];
	out[5] = -vy[1];
	out[6] = vz[1];
	out[7] = t[1];
	out[8] = vx[2];
	out[9] = -vy[2];
	out[10] = vz[2];
	out[11] = t[2];
}
static void bonemat_fromaxisorg(float *out, vec3_t axis[3], const float t[3])
{
	out[0] = axis[0][0];
	out[1] = axis[1][0];
	out[2] = axis[2][0];
	out[3] = t[0];
	out[4] = axis[0][1];
	out[5] = axis[1][1];
	out[6] = axis[2][1];
	out[7] = t[1];
	out[8] = axis[0][2];
	out[9] = axis[1][2];
	out[10]= axis[2][2];
	out[11]= t[2];
}
static void bonemat_fromentity(world_t *w, wedict_t *ed, float *trans)
{
	vec3_t d[3], a;
	model_t *mod;
	mod = w->Get_CModel(w, ed->v->modelindex);
	a[0] = ed->v->angles[0];
	a[1] = ed->v->angles[1];
	a[2] = ed->v->angles[2];
	if (!mod || mod->type == mod_alias)
	{
		a[0] *= r_meshpitch.value;
		a[2] *= r_meshroll.value;
	}
	AngleVectors(a, d[0], d[1], d[2]);
	bonemat_fromqcvectors(trans, d[0], d[1], d[2], ed->v->origin);
}
static void bonemat_toqcvectors(const float *in, pvec_t vx[3], pvec_t vy[3], pvec_t vz[3], pvec_t t[3])
{
	vx[0] = in[0];
	vx[1] = in[4];
	vx[2] = in[8];
	vy[0] = -in[1];
	vy[1] = -in[5];
	vy[2] = -in[9];
	vz[0] = in[2];
	vz[1] = in[6];
	vz[2] = in[10];
	t [0] = in[3];
	t [1] = in[7];
	t [2] = in[11];
}
static void bonemat_toaxisorg(const float *src, vec3_t axis[3], float t[3])
{
	axis[0][0] = src[0];
	axis[0][1] = src[4];
	axis[0][2] = src[8];
	axis[1][0] = src[1];
	axis[1][1] = src[5];
	axis[1][2] = src[9];
	axis[2][0] = src[2];
	axis[2][1] = src[6];
	axis[2][2] = src[10];
	t[0] = src[3];
	t[1] = src[7];
	t[2] = src[11];
}

static void bonematident_toqcvectors(float vx[3], float vy[3], float vz[3], float t[3])
{
	vx[0] = 1;
	vx[1] = 0;
	vx[2] = 0;
	vy[0] = -0;
	vy[1] = -1;
	vy[2] = -0;
	vz[0] = 0;
	vz[1] = 0;
	vz[2] = 1;
	t [0] = 0;
	t [1] = 0;
	t [2] = 0;
}


static qboolean pendingkill; /*states that there is a skel waiting to be killed*/
#ifdef RAGDOLL
static void rag_uninstanciate(skelobject_t *sko);
static int rag_finddollbody(doll_t *d, char *bodyname)
{
	int i;
	for (i = 0; i < d->numbodies; i++)
	{
		if (!strcmp(d->body[i].name, bodyname))
			return i;
	}
	return -1;
}
static int rag_finddolljoint(doll_t *d, char *name)
{
	int i;
	for (i = 0; i < d->numjoints; i++)
	{
		if (!strcmp(d->joint[i].name, name))
			return i;
	}
	return -1;
}

typedef struct {
	qboolean errors;
	doll_t *d;
	int numbones;
	galiasbone_t *bones;

	rbebodyinfo_t *body;
	rbejointinfo_t *joint;

	rbebodyinfo_t defbody;
	rbejointinfo_t defjoint;
} dollcreatectx_t;
static dollcreatectx_t *rag_createdoll(model_t *mod, const char *fname, int numbones)
{
	int i;
	dollcreatectx_t *ctx;
	int nummodbones = Mod_GetNumBones(mod, false);
	if (nummodbones != numbones || !numbones)
		return NULL;

	ctx = malloc(sizeof(*ctx));

	ctx->bones = Mod_GetBoneInfo(mod, &ctx->numbones);
	ctx->errors = 0;

	memset(&ctx->defbody, 0, sizeof(ctx->defbody));
	ctx->defbody.animate = true;
	ctx->defbody.geomshape = GEOMTYPE_BOX;
	ctx->defbody.dimensions[0] = 4;
	ctx->defbody.dimensions[1] = 4;
	ctx->defbody.dimensions[2] = 4;
	ctx->defbody.mass = 1;
	ctx->defbody.orient = false;

	memset(&ctx->defjoint, 0, sizeof(ctx->defjoint));
	ctx->defjoint.startenabled = true;
	ctx->defjoint.axis[1] = 1;
	ctx->defjoint.axis2[2] = 1;
	ctx->defjoint.ERP = 0.2;	//use ODE defaults
	ctx->defjoint.ERP2 = 0.2;
	ctx->defjoint.CFM = 1e-5;
	ctx->defjoint.CFM2 = 1e-5;

	ctx->d = BZ_Malloc(sizeof(*ctx->d));
	ctx->d->next = dolllist;
	ctx->d->name = strdup(fname);
	ctx->d->model = mod;
	ctx->d->refanim = -1;	//skin pose.
	ctx->d->numbodies = 0;
	ctx->d->body = NULL;
	ctx->d->numjoints = 0;
	ctx->d->uses = 0;
	ctx->d->joint = NULL;

	ctx->d->numbones = min(numbones, ctx->numbones);
	ctx->d->bone = BZ_Malloc(sizeof(*ctx->d->bone) * ctx->d->numbones);
	for (i = 0; i < ctx->d->numbones; i++)
		ctx->d->bone[i].bodyidx = -1;

	return ctx;
}
//returns true if the command was recognised. false if the command is for something else.
static qboolean rag_dollline(dollcreatectx_t *ctx, int linenum)
{
	int i;
	int argc;
	char *cmd, *val;
	doll_t *d = ctx->d;

	argc = Cmd_Argc();
	cmd = Cmd_Argv(0);
	val = Cmd_Argv(1);

	if (!argc)
	{
	}
	else if (argc == 2 && !stricmp(cmd, "refpose") && !strcmp(val, "skin"))
		ctx->d->refanim = -1;
	else if (argc == 3 && !stricmp(cmd, "refpose"))
	{
		ctx->d->refanim = atoi(val);
		ctx->d->refanimtime = atoi(Cmd_Argv(2));
	}
	//nettest: `spawnpose reference` = build the doll AT the reference pose (skip re-posing bodies to the
	//entity's current anim), so the bodies start coincident with their baked joint anchors => no initial
	//joint-yank/scrunch.  Default (no keyword) = the stock behaviour (re-pose to the entity's anim).
	else if (argc == 2 && !stricmp(cmd, "spawnpose") && !strcmp(val, "reference"))
		ctx->d->spawnatref = true;
	//nettest: `spawnpose current` = bake bodies+joints at the entity's CURRENT skeleton pose (the death pose
	//cloned in via skel_copybones) instead of the reference pose - so the ragdoll STARTS in that pose with no
	//yank (both bodies of a joint still move by the same emat).  Requires the ref->current axis rotation below.
	else if (argc == 2 && !stricmp(cmd, "spawnpose") && !strcmp(val, "current"))
		ctx->d->spawnatcur = true;
	//create a new body
	else if (argc == 3 && !stricmp(cmd, "body"))
	{
		int boneidx = Mod_TagNumForName(d->model, Cmd_Argv(2), 0)-1;
		ctx->joint = NULL;
		ctx->body = NULL;
		if (boneidx >= 0)
		{
			d->body = BZ_Realloc(d->body, sizeof(*d->body)*(d->numbodies+1));
			ctx->body = &d->body[d->numbodies];
			d->bone[boneidx].bodyidx = d->numbodies;
			d->numbodies++;

			*ctx->body = ctx->defbody;
			Q_strncpyz(ctx->body->name, Cmd_Argv(1), sizeof(ctx->body->name));
			ctx->body->bone = boneidx;
		}
		else if (!ctx->errors++)
			Con_Printf("^[Unable to create body \"%s\" because bone \"%s\" does not exist in %s\\edit\\%s:%i^]\n", Cmd_Argv(1), Cmd_Argv(2), d->model?d->model->name:"<NOMODEL>", d->name, linenum);
	}
	//create a new joint
	else if (argc >= 2 && !stricmp(cmd, "joint"))
	{
		char *name;
		ctx->joint = NULL;
		ctx->body = NULL;
		d->joint = BZ_Realloc(d->joint, sizeof(*d->joint)*(d->numjoints+1));
		ctx->joint = &d->joint[d->numjoints];
		*ctx->joint = ctx->defjoint;
		Q_strncpyz(ctx->joint->name, Cmd_Argv(1), sizeof(ctx->joint->name));
		name = Cmd_Argv(2);
		ctx->joint->body1 = *name?rag_finddollbody(d, name):-1;
		if (*name && ctx->joint->body1 < 0)
		{
			if (!ctx->errors++)
				Con_Printf("^[Joint \"%s\" joins invalid body \"%s\"\\edit\\%s:%i^]\n", ctx->joint->name, name, d->name, linenum);
			return true;
		}
		name = Cmd_Argv(3);
		ctx->joint->body2 = *name?rag_finddollbody(d, name):-1;
		if (*name && (ctx->joint->body2 < 0 || ctx->joint->body2 == ctx->joint->body1))
		{
			if (!ctx->errors++)
			{
				if (ctx->joint->body2 == ctx->joint->body1)
					Con_Printf("^[Joint \"%s\" joins body \"%s\" to itself\\edit\\%s:%i^]\n", ctx->joint->name, name, d->name, linenum);
				else
					Con_Printf("^[Joint \"%s\" joins invalid body \"%s\"\\edit\\%s:%i^]\n", ctx->joint->name, name, d->name, linenum);
			}
			return true;
		}
		ctx->joint->bonepivot = d->body[(ctx->joint->body2 >= 0)?ctx->joint->body2:ctx->joint->body1].bone;	//default the pivot object to the bone of the second object.

		if (ctx->joint->body1 >= 0 || ctx->joint->body2 >= 0)
			d->numjoints++;
		else if (!ctx->errors++)
			Con_Printf("^[Joint property \"%s\" not recognised\\edit\\%s:%i^]\n", ctx->joint->name, d->name, linenum);
	}
	else if (argc == 2 && !stricmp(cmd, "updatebody"))
	{
		ctx->joint = NULL;
		ctx->body = NULL;
		if (!strcmp(val, "default"))
			ctx->body = &ctx->defbody;
		else
		{
			i = rag_finddollbody(d, val);
			if (i >= 0)
				ctx->body = &d->body[i];
			else if (!ctx->errors++)
				Con_Printf("^[Cannot update body \"%s\"\\edit\\%s:%i^]\n", ctx->body->name, d->name, linenum);
		}
	}
	else if (argc == 2 && !stricmp(cmd, "updatejoint"))
	{
		ctx->joint = NULL;
		ctx->body = NULL;
		if (!strcmp(val, "default"))
			ctx->joint = &ctx->defjoint;
		else
		{
			i = rag_finddolljoint(d, val);
			if (i >= 0)
				ctx->joint = &d->joint[i];
			else if (!ctx->errors++)
				Con_Printf("^[Cannot update joint \"%s\"\\edit\\%s:%i^]\n", ctx->joint->name, d->name, linenum);
		}
	}

	//body properties
	else if (ctx->body && argc == 2 && !stricmp(cmd, "shape"))
	{
		if (!stricmp(val, "box"))
			ctx->body->geomshape = GEOMTYPE_BOX;
		else if (!stricmp(val, "sphere"))
			ctx->body->geomshape = GEOMTYPE_SPHERE;
		else if (!stricmp(val, "cylinder"))
			ctx->body->geomshape = GEOMTYPE_CYLINDER;
		else if (!stricmp(val, "capsule"))
			ctx->body->geomshape = GEOMTYPE_CAPSULE;
		else if (!ctx->errors++)
			Con_Printf("^[Joint shape \"%s\" not recognised\\edit\\%s:%i^]\n", val, d->name, linenum);
	}
	else if (ctx->body && argc == 2 && !stricmp(cmd, "animate"))
		ctx->body->animate = atof(val);
	else if (ctx->body && argc == 2 && !stricmp(cmd, "draw"))
		ctx->body->draw = atoi(val);
	else if (ctx->body && argc == 2 && !stricmp(cmd, "mass"))
		ctx->body->mass = atof(val);
	else if (ctx->body && argc == 2 && (!stricmp(cmd, "dimensions") || !stricmp(cmd, "size")))
		ctx->body->dimensions[0] = ctx->body->dimensions[1] = ctx->body->dimensions[2] = atof(val);
	else if (ctx->body && argc == 3 && (!stricmp(cmd, "dimensions") || !stricmp(cmd, "size")))
	{
		ctx->body->dimensions[0] = ctx->body->dimensions[1] = atof(val);
		ctx->body->dimensions[2] = atoi(Cmd_Argv(2));
	}
	else if (ctx->body && argc == 4 && (!stricmp(cmd, "dimensions") || !stricmp(cmd, "size")))
	{
		ctx->body->dimensions[0] = atof(val);
		ctx->body->dimensions[1] = atof(Cmd_Argv(2));
		ctx->body->dimensions[2] = atof(Cmd_Argv(3));
	}
	else if (ctx->body && (argc == 4 || argc == 7) && !stricmp(cmd, "offset"))
	{
		vec3_t ang;
		ctx->body->isoffset = true;
		ctx->body->relmatrix[3] = atof(val);
		ctx->body->relmatrix[7] = atof(Cmd_Argv(2));
		ctx->body->relmatrix[11] = atof(Cmd_Argv(3));
		// Optional pitch, yaw, roll in degrees; e.g. turn a capsule's local Z onto the limb's Y.
		ang[0] = argc == 7 ? atof(Cmd_Argv(4)) : 0;
		ang[1] = argc == 7 ? atof(Cmd_Argv(5)) : 0;
		ang[2] = argc == 7 ? atof(Cmd_Argv(6)) : 0;
		AngleVectorsFLU(ang, &ctx->body->relmatrix[0], &ctx->body->relmatrix[4], &ctx->body->relmatrix[8]);
		Matrix3x4_Invert_Simple(ctx->body->relmatrix, ctx->body->inverserelmatrix);
	}

	//joint properties
	else if (ctx->joint && argc == 2 && !stricmp(cmd, "type"))
	{
		if (!stricmp(val, "fixed"))
			ctx->joint->type = JOINTTYPE_FIXED;
		else if (!stricmp(val, "point"))
			ctx->joint->type = JOINTTYPE_POINT;
		else if (!stricmp(val, "hinge"))
			ctx->joint->type = JOINTTYPE_HINGE;
		else if (!stricmp(val, "slider"))
			ctx->joint->type = JOINTTYPE_SLIDER;
		else if (!stricmp(val, "universal"))
			ctx->joint->type = JOINTTYPE_UNIVERSAL;
		else if (!stricmp(val, "hinge2"))
			ctx->joint->type = JOINTTYPE_HINGE2;
	}
	else if (ctx->joint && argc == 2 && !stricmp(cmd, "draw"))
		ctx->joint->draw = atoi(val);
	else if (ctx->joint && argc == 2 && !stricmp(cmd, "enabled"))
		ctx->joint->startenabled = atoi(val)?true:false;
	else if (ctx->joint && argc == 2 && !stricmp(cmd, "ERP"))
		ctx->joint->ERP = atof(val);
	else if (ctx->joint && argc == 2 && !stricmp(cmd, "ERP2"))
		ctx->joint->ERP2 = atof(val);
	else if (ctx->joint && argc == 2 && !stricmp(cmd, "CFM"))
		ctx->joint->CFM = atof(val);
	else if (ctx->joint && argc == 2 && !stricmp(cmd, "CFM2"))
		ctx->joint->CFM2 = atof(val);
	else if (ctx->joint && argc == 2 && !stricmp(cmd, "FMax"))
		ctx->joint->FMax = atof(val);
	else if (ctx->joint && argc == 2 && !stricmp(cmd, "FMax2"))
		ctx->joint->FMax2 = atof(val);
	else if (ctx->joint && argc == 2 && !stricmp(cmd, "HiStop"))
		ctx->joint->HiStop = atof(val);
	else if (ctx->joint && argc == 2 && !stricmp(cmd, "HiStop2"))
		ctx->joint->HiStop2 = atof(val);
	else if (ctx->joint && argc == 2 && !stricmp(cmd, "LoStop"))
		ctx->joint->LoStop = atof(val);
	else if (ctx->joint && argc == 2 && !stricmp(cmd, "LoStop2"))
		ctx->joint->LoStop2 = atof(val);
	else if (ctx->joint && argc == 4 && !stricmp(cmd, "axis"))
	{
		ctx->joint->axis[0] = atof(val);
		ctx->joint->axis[1] = atof(Cmd_Argv(2));
		ctx->joint->axis[2] = atof(Cmd_Argv(3));
	}
	else if (ctx->joint && argc == 4 && !stricmp(cmd, "axis2"))
	{
		ctx->joint->axis2[0] = atof(val);
		ctx->joint->axis2[1] = atof(Cmd_Argv(2));
		ctx->joint->axis2[2] = atof(Cmd_Argv(3));
	}
	else if (ctx->joint && argc == 4 && !stricmp(cmd, "offset"))
	{
		ctx->joint->offset[0] = atof(val);
		ctx->joint->offset[1] = atof(Cmd_Argv(2));
		ctx->joint->offset[2] = atof(Cmd_Argv(3));
	}
	else if (ctx->joint && ctx->joint != &ctx->defjoint && (argc == 2 || argc == 5) && !stricmp(cmd, "pivot"))
	{
		//the origin is specified in base-frame model space
		//we need to make it relative to the joint's bodies
		char *bone = val;
		i = Mod_TagNumForName(d->model, bone, 0)-1;
		if (argc > 2)
		{
			ctx->joint->offset[0] = atof(Cmd_Argv(2));
			ctx->joint->offset[1] = atof(Cmd_Argv(3));
			ctx->joint->offset[2] = atof(Cmd_Argv(4));
		}
		if (i >= 0)
		{
			ctx->joint->bonepivot = i;
			//Matrix3x4_Multiply(omat, bones[i].inverse, joint->orgmatrix);
		}
		else if (!ctx->errors++)
			Con_Printf("^[Directive \"%s\" not understood or invalid\\edit\\%s:%i^]\n", cmd, d->name, linenum);
	}
	else
		return false;

	return true;
};
static doll_t *rag_finishdoll(dollcreatectx_t *ctx)
{
	doll_t *d = ctx->d;
	int i;

	d->drawn = false;
	for (i = 0; i < d->numbodies; i++)
	{
		if (d->body[i].draw)
		{
			d->drawn = true;
			break;
		}
	}
	if (i == d->numbodies)
	for (i = 0; i < d->numjoints; i++)
	{
		if (d->joint[i].draw)
		{
			d->drawn = true;
			break;
		}
	}

	free(ctx);

	if (!d->numbodies)
	{
		rag_freedoll(d);
		return NULL;
	}
	return d;
};

doll_t *rag_createdollfromstring(model_t *mod, const char *fname, int numbones, const char *file)
{
	int linenum = 0;
	dollcreatectx_t *ctx;
	ctx = rag_createdoll(mod, fname, numbones);
	if (!ctx)
		return NULL;
	
	while(file && *file)
	{
		linenum++;
		file = Cmd_TokenizeString(file, false, false);

		if (!rag_dollline(ctx, linenum))
			if (!ctx->errors++)
				Con_Printf("^[Directive \"%s\" not understood or invalid\\edit\\%s:%i^]\n", Cmd_Argv(0), ctx->d->name, linenum);
	}
	return rag_finishdoll(ctx);
}

static doll_t *rag_loaddoll(model_t *mod, char *fname, int numbones)
{
	doll_t *d;
	void *fptr = NULL;

	for (d = dolllist; d; d = d->next)
	{
		if (d->model == mod)
			if (!strcmp(d->name, fname))
				return d;
	}

	FS_LoadFile(fname, &fptr);
	if (!fptr)
	{
#ifndef SERVERONLY
		CL_CheckOrEnqueDownloadFile(fname, NULL, 0);
#endif
		return NULL;
	}

	d = rag_createdollfromstring(mod, fname, numbones, fptr);
	FS_FreeFile(fptr);

	if (d)
	{
		d->next = dolllist;
		dolllist = d;
	}
	return d;
}
//FTESurf Patch 2309: a doll from a Source model's .phy (model_t.SourceRagdoll), cached like a file doll.  A body is its
//solid's hull box in the bone's frame, or a capsule down an axis 1.6x the others.  Source limits are degrees about the
//child bone's bind-pose axes: one free axis is a hinge, more a cone (the widest swing) with a twist about x (down the
//bone), none a weld.  Body names keep the bone's tail: the Box3D backend lets forearm/calf/hand/foot touch the torso.
static void rag_sourcename(const char *bone, int idx, char *out, size_t outsize)
{
	char tail[27];
	size_t len = strlen(bone), i;
	const char *from = len > sizeof(tail)-1 ? bone + len - (sizeof(tail)-1) : bone;
	for (i = 0; from[i] && i < sizeof(tail)-1; i++)
		tail[i] = (from[i] == ' ' || from[i] == '"' || from[i] == '.') ? '_' : (from[i] >= 'A' && from[i] <= 'Z') ? from[i] - 'A' + 'a' : from[i];
	tail[i] = 0;
	Q_snprintfz(out, outsize, "b%i_%s", idx, tail);
}
static doll_t *rag_loadsourcedoll(model_t *mod, int numbones)
{
	char name[MAX_QPATH+4], (*bname)[32];
	srcragdoll_t *s;
	galiasbone_t *bones;
	doll_t *d;
	char *text;
	size_t tsz, used = 0;
	int nb, i, k, *bone, nfree, freeaxis, bodies = 0, joints = 0;
	float bmat[12], ax[3][3];
	vec3_t ext, ctr;

	Q_snprintfz(name, sizeof(name), "%s#phy", mod->name);
	for (d = dolllist; d; d = d->next)
		if (d->model == mod && !strcmp(d->name, name))
			return d;
	bones = Mod_GetBoneInfo(mod, &nb);
	if (!mod->SourceRagdoll || !bones || nb != numbones)
		return NULL;
	s = Z_Malloc(sizeof(*s));
	if (!mod->SourceRagdoll(mod, s) || s->numsolids > SRCRAG_MAX || s->numconstraints > SRCRAG_MAX)
	{
		Z_Free(s);
		return NULL;
	}
	bone = Z_Malloc(sizeof(*bone) * SRCRAG_MAX);
	bname = Z_Malloc(sizeof(*bname) * SRCRAG_MAX);
	tsz = 64 + (s->numsolids + s->numconstraints) * 320;
	text = Z_Malloc(tsz);
#define RAG_EMIT(...) do { if (used < tsz) { Q_snprintfz(text + used, tsz - used, __VA_ARGS__); used += strlen(text + used); } } while (0)
	RAG_EMIT("updatebody default\nanimate 0\n");
	for (i = 0; i < s->numsolids; i++)
	{
		srcragsolid_t *so = &s->solid[i];
		int a1, a2, axis = 0;
		bone[i] = Mod_TagNumForName(mod, so->bone, 0) - 1;
		if (bone[i] < 0)
			continue;
		VectorSubtract(so->maxs, so->mins, ext);
		VectorAvg(so->maxs, so->mins, ctr);
		for (k = 1; k < 3; k++)
			if (ext[k] > ext[axis])
				axis = k;
		a1 = (axis + 1) % 3;
		a2 = (axis + 2) % 3;
		rag_sourcename(so->bone, i, bname[i], sizeof(bname[i]));
		RAG_EMIT("body %s \"%s\"\nmass %g\n", bname[i], so->bone, so->mass > 0 ? so->mass : 1);
		if (ext[axis] >= 1.6f * max(ext[a1], ext[a2]))
		{	//capsule z onto the long axis: x is pitch -90, y roll 90 (AngleVectorsFLU)
			float r = (ext[a1] + ext[a2]) * 0.25f;
			RAG_EMIT("shape capsule\ndimensions %g %g %g\noffset %g %g %g %g 0 %g\n", r, r, max(0.1f, ext[axis] - 2*r),
				ctr[0], ctr[1], ctr[2], axis == 0 ? -90.f : 0.f, axis == 1 ? 90.f : 0.f);
		}
		else
			RAG_EMIT("shape box\ndimensions %g %g %g\noffset %g %g %g\n", ext[0], ext[1], ext[2], ctr[0], ctr[1], ctr[2]);
		bodies++;
	}
	for (i = 0; i < s->numconstraints; i++)
	{
		srcragconstraint_t *c = &s->constraint[i];
		const float *l[3] = {c->limit[0], c->limit[1], c->limit[2]};
		if (bone[c->parent] < 0 || bone[c->child] < 0)
			continue;
		Matrix3x4_Invert_Simple(bones[bone[c->child]].inverse, bmat);	//the child's bind pose, bone to model
		for (k = 0, nfree = 0, freeaxis = 0; k < 3; k++)
		{
			VectorSet(ax[k], bmat[k], bmat[4+k], bmat[8+k]);
			VectorNormalize(ax[k]);
			if (l[k][1] - l[k][0] > 1)
			{
				nfree++;
				freeaxis = k;
			}
		}
		RAG_EMIT("joint j%i %s %s\n", i, bname[c->parent], bname[c->child]);
		if (!nfree)
			RAG_EMIT("type fixed\n");
		else if (nfree == 1)
			RAG_EMIT("type hinge\naxis %g %g %g\nlostop %g\nhistop %g\n", ax[freeaxis][0], ax[freeaxis][1], ax[freeaxis][2],
				l[freeaxis][0] * (M_PI/180), l[freeaxis][1] * (M_PI/180));
		else
		{
			float cone = max(max(fabs(l[1][0]), fabs(l[1][1])), max(fabs(l[2][0]), fabs(l[2][1]))) * (M_PI/180);
			qboolean twist = l[0][1] - l[0][0] > 1;
			RAG_EMIT("type point\naxis %g %g %g\nhistop %g\nlostop2 %g\nhistop2 %g\n", ax[0][0], ax[0][1], ax[0][2],
				max(cone, 0.05f), twist ? l[0][0] * (M_PI/180) : -0.02f, twist ? l[0][1] * (M_PI/180) : 0.02f);
		}
		joints++;
	}
#undef RAG_EMIT
	d = (used < tsz - 1 && bodies >= 2) ? rag_createdollfromstring(mod, name, numbones, text) : NULL;
	Con_DPrintf("ragdoll %s: %i of %i solids, %i of %i constraints from the .phy%s\n", mod->name, bodies, s->numsolids,
		joints, s->numconstraints, d ? "" : " -- not built");
	if (d)
	{
		d->next = dolllist;
		dolllist = d;
	}
	Z_Free(text);
	Z_Free(bname);
	Z_Free(bone);
	Z_Free(s);
	return d;
}

void rag_freedoll(doll_t *doll)
{
	int i;
	if (doll->uses)
	{
		for (i = 0; i < numskelobjectsused; i++)
		{
			if (skelobjects[i].doll == doll)
			{
				rag_uninstanciate(&skelobjects[i]);
				if (!doll->uses)
					break;
			}
		}
	}
	BZ_Free(doll->bone);
	BZ_Free(doll->body);
	BZ_Free(doll->joint);
	free(doll->name);
	BZ_Free(doll);
}

void rag_uninstanciateall(void)
{
	int i;
	for (i = 0; i < numskelobjectsused; i++)
	{
		rag_uninstanciate(&skelobjects[i]);
	}
}
void rag_flushdolls(qboolean force)
{
	doll_t *d, **link;
	if (force)
		rag_uninstanciateall();
	for (link = &dolllist; *link; )
	{
		d = *link;
		if (!d->uses)
		{
			*link = d->next;
			rag_freedoll(d);
		}
		else
			link = &(*link)->next;
	}
}

#if 0
static void skel_integrate(pubprogfuncs_t *prinst, skelobject_t *sko, skelobject_t *skelobjsrc, float ft, float mmat[12])
{
	trace_t t;
	vec3_t npos, opos, wnpos, wopos;
	vec3_t move;
	float wantmat[12];
	world_t *w = prinst->parms->user;
	body_t *b;
	float gravity = 800;
	int bone, bno;
	int boffs;
	galiasbone_t *boneinfo = Mod_GetBoneInfo(sko->model);
	if (!boneinfo)
		return;

	for (bone = 0, bno = 0, b = sko->body; bone < sko->numbones; bone++)
	{
		boffs = bone*12;
		/*if this bone is positioned using a physical body...*/
		if (bno < sko->numbodies && b->jointo == boffs)
		{
			if (skelobjsrc)
			{
				/*attempt to move to target*/
				if (boneinfo[bone].parent >= 0)
				{
					Matrix3x4_Multiply(skelobjsrc->bonematrix+boffs, sko->bonematrix+12*boneinfo[bone].parent, wantmat);
				}
				else
				{
					Vector4Copy(skelobjsrc->bonematrix+boffs+0, wantmat+0);
					Vector4Copy(skelobjsrc->bonematrix+boffs+4, wantmat+4);
					Vector4Copy(skelobjsrc->bonematrix+boffs+8, wantmat+8);
				}
				b->vel[0] = (wantmat[3 ] - sko->bonematrix[b->jointo + 3 ])/ft;
				b->vel[1] = (wantmat[7 ] - sko->bonematrix[b->jointo + 7 ])/ft;
				b->vel[2] = (wantmat[11] - sko->bonematrix[b->jointo + 11])/ft;
			}
			else
			{
				/*handle gravity*/
				b->vel[2] = b->vel[2] - gravity * ft / 2;
			}

			VectorScale(b->vel, ft, move);

			opos[0] = sko->bonematrix[b->jointo + 3 ];
			opos[1] = sko->bonematrix[b->jointo + 7 ];
			opos[2] = sko->bonematrix[b->jointo + 11];
			npos[0] = opos[0] + move[0];
			npos[1] = opos[1] + move[1];
			npos[2] = opos[2] + move[2];

			Matrix3x4_RM_Transform3(mmat, opos, wopos);
			Matrix3x4_RM_Transform3(mmat, npos, wnpos);

			t = World_Move(w, wopos, vec3_origin, vec3_origin, wnpos, MOVE_NOMONSTERS, w->edicts);
			if (t.startsolid)
				t.fraction = 1;
			else if (t.fraction < 1)
			{
				/*clip the velocity*/
				float backoff = -DotProduct (b->vel, t.plane.normal) * 1.9; /*teehee, bouncy corpses*/
				VectorMA(b->vel, backoff, t.plane.normal, b->vel);
			}
			if (skelobjsrc)
			{
				VectorCopy(wantmat+0, sko->bonematrix+b->jointo+0);
				VectorCopy(wantmat+4, sko->bonematrix+b->jointo+4);
				VectorCopy(wantmat+8, sko->bonematrix+b->jointo+8);
			}

			sko->bonematrix[b->jointo + 3 ] += move[0] * t.fraction;
			sko->bonematrix[b->jointo + 7 ] += move[1] * t.fraction;
			sko->bonematrix[b->jointo + 11] += move[2] * t.fraction;

			if (!skelobjsrc)
				b->vel[2] = b->vel[2] - gravity * ft / 2;

			b++;
			bno++;
		}
		else if (skelobjsrc)
		{
			/*directly copy animation skeleton*/
			if (boneinfo[bone].parent >= 0)
			{
				Matrix3x4_Multiply(skelobjsrc->bonematrix+boffs, sko->bonematrix+12*boneinfo[bone].parent, sko->bonematrix+boffs);
			}
			else
			{
				Vector4Copy(skelobjsrc->bonematrix+boffs+0, sko->bonematrix+boffs+0);
				Vector4Copy(skelobjsrc->bonematrix+boffs+4, sko->bonematrix+boffs+4);
				Vector4Copy(skelobjsrc->bonematrix+boffs+8, sko->bonematrix+boffs+8);
			}
		}
		else
		{
			/*retain the old relation*/
			/*FIXME*/
		}
	}
	/*debugging*/
#if 0
	/*draw points*/
	for (bone = 0; p < sko->numbones; bone++)
	{
		opos[0] = sko->bonematrix[bone*12 + 3 ];
		opos[1] = sko->bonematrix[bone*12 + 7 ];
		opos[2] = sko->bonematrix[bone*12 + 11];
		Matrix3x4_RM_Transform3(mmat, opos, wopos);
		P_RunParticleEffectTypeString(wopos, vec3_origin, 1, "ragdolltest");
	}
#endif
}
#endif
#endif

static void skel_generateragdoll_f_bones(vfsfile_t *f, galiasbone_t *bones, int numbones, int parent, int indent)
{
	int i, j;
	for (i = 0; i < numbones; i++)
	{
		if (bones[i].parent == parent)
		{
			VFS_PUTS(f, "//");
			for (j = 0; j < indent; j++)
				VFS_PUTS(f, "\t");
			VFS_PUTS(f, va("%i %s\n", i, bones[i].name));
			skel_generateragdoll_f_bones(f, bones, numbones, i, indent+1);
		}
	}
}
void skel_generateragdoll_f(void)
{
	char *modname = Cmd_Argv(1);
	char *outname;
	model_t *mod;
	galiasbone_t *bones;
	vfsfile_t *f;
	int i;
	int numbones;
	if (Cmd_IsInsecure())
	{
		Con_Printf("%s is not permitted from untrusted commands\n", Cmd_Argv(0));
		return;
	}
	mod = Mod_ForName(modname, MLV_SILENT);
	if (!mod)
	{
		Con_Printf("Cannot open %s\n", modname);
		return;
	}
	bones = Mod_GetBoneInfo(mod, &numbones);
	if (!bones || numbones < 1)
	{
		Con_Printf("Model %s has no bones\n", modname);
		return;
	}
	outname = va("%s.doll", mod->name);
	
	f = FS_OpenVFS(outname, "wb", FS_GAMEONLY);
	if (!f)
	{
		Con_Printf("Cannot write %s\n", outname);
		return;
	}
	VFS_PUTS(f, va("//basic ragdoll info for model %s\n", mod->name));
	VFS_PUTS(f, va("//generated with: %s %s\n", Cmd_Argv(0), Cmd_Args()));
	VFS_PUTS(f, "//this file will need editing by hand\n");
	VFS_PUTS(f, "//use the flush command to reload this file\n");

	//print background bone info.
	VFS_PUTS(f, "\n//bones are as follows:\n");
	skel_generateragdoll_f_bones(f, bones, numbones, -1, 0);

	//print background frame info.
	VFS_PUTS(f, "\n//frames are as follows:\n");
	for (i = 0; i < 32768; i++)
	{
		char *fname;
		int numframes;
		float duration;
		qboolean loop;
		int act;
		if (!Mod_FrameInfoForNum(mod, 0, i, &fname, &numframes, &duration, &loop, &act))
			break;
		VFS_PUTS(f, va("//%i %s (%i frames) (%f secs)%s", i, fname, numframes, duration, loop?" (loop)":""));
	}
	if (i == 0)
		VFS_PUTS(f, "//NO FRAME INFO\n");

	VFS_PUTS(f, "\n//reference pose that offsets are defined in terms of\n");
	if (mod->type == mod_halflife)
		VFS_PUTS(f, "refpose 0 0.0 //use first anim's first pose\n");
	else
		VFS_PUTS(f, "refpose skin\n");

	//print background frame info.
	VFS_PUTS(f, "\n//skins are as follows:\n");
	for (i = 0; i < 32768; i++)
	{
		const char *sname;
		sname = Mod_SkinNameForNum(mod, 0, i);
		if (!sname)
			break;
		VFS_PUTS(f, va("//%i %s", i, sname));
	}
	if (i == 0)
		VFS_PUTS(f, "//NO SKIN INFO\n");

	VFS_PUTS(f, "\nupdatebody default\n");
	VFS_PUTS(f, "\tshape box	//one of box, sphere, cylinder, capsule\n");
	VFS_PUTS(f, "\tdimensions 8 8 8\n");
	VFS_PUTS(f, "\tdraw 1		//1 for visualising debug, 0 for release\n");
	VFS_PUTS(f, "\tanimate 1	//0 will always be limp\n");
	VFS_PUTS(f, "\n");

	//FIXME: only write out the bodies specified as arguments, and with no //
	for (i = 0; i < numbones; i++)
		VFS_PUTS(f, va("//body \"b_%s\" \"%s\"\n", bones[i].name, bones[i].name));
	VFS_PUTS(f, "\n");

	VFS_PUTS(f, "updatejoint default\n");
	VFS_PUTS(f, "\ttype hinge	//one of fixed, point, hinge, slider, universal, hinge2\n");
	VFS_PUTS(f, "\t//histop 1\n");
	VFS_PUTS(f, "\t//lostop -1\n");
	VFS_PUTS(f, "\t//histop2 1\n");
	VFS_PUTS(f, "\t//lostop2 -1\n");
	VFS_PUTS(f, "\t//erp\n");
	VFS_PUTS(f, "\t//erp2\n");
	VFS_PUTS(f, "\t//cfm\n");
	VFS_PUTS(f, "\t//cfm2\n");
	VFS_PUTS(f, "\t//fmax\n");
	VFS_PUTS(f, "\t//fmax2\n");
	VFS_PUTS(f, "\n");

	for (i = 0; i < numbones; i++)
	{
		if (bones[i].parent >= 0)	//don't generate joints for root bones. FIXME: also skip omitted bodies from argument list.
		{
			VFS_PUTS(f, va("//joint j_%s b_%s b_%s\n", bones[i].name, bones[bones[i].parent].name, bones[i].name));
			//FIXME: calc the extents in each pose and set the hi/lo stops.
		}
	}
	VFS_PUTS(f, "\n");

	VFS_CLOSE(f);
}
void skel_info_f(void)
{
	int i;
	for (i = 0; i < numskelobjectsused; i++)
	{
		if (skelobjects[i].world)
		{
#if defined(HAVE_CLIENT) && defined(CSQC_DAT)
			extern world_t csqc_world;
#endif
			Con_Printf("doll %i:\n", i);
#ifndef CLIENTONLY
			if (skelobjects[i].world == &sv.world)
				Con_Printf(" SSQC\n");
#endif
#if defined(HAVE_CLIENT) && defined(CSQC_DAT)
			if (skelobjects[i].world == &csqc_world)
				Con_Printf(" CSQC\n");
#endif
			Con_Printf(" type: %s\n", (skelobjects[i].type == SKEL_RELATIVE)?"parentspace":"modelspace");
			if (skelobjects[i].model)
				Con_Printf(" model: %s\n", skelobjects[i].model->name);
			Con_Printf(" bone count: %i\n", skelobjects[i].numbones);
#ifdef RAGDOLL
			if (skelobjects[i].doll)
			{
				Con_Printf(" ragdoll: %s%s\n", skelobjects[i].doll->name, ((skelobjects[i].doll == skelobjects[i].model->dollinfo)?" (model default)":""));
				Con_Printf(" phys bodies: %i\n", skelobjects[i].doll->numbodies);
				Con_Printf(" ragdoll scale: %g\n", skelobjects[i].ragscale);
#if defined(HAVE_CLIENT) && defined(CSQC_DAT)
				if (skelobjects[i].interpolate)
				{
					extern float csqc_ragdoll_fraction;
					Con_Printf(" render interpolation: on (%.3f)\n", csqc_ragdoll_fraction);
				}
#endif
			}
			if (skelobjects[i].entity)
				Con_Printf(" entity: %i (%s)\n", skelobjects[i].entity->entnum, skelobjects[i].world->progs->StringToNative(skelobjects[i].world->progs, skelobjects[i].entity->v->classname));
#endif
		}
	}
}

/*models were purged. reset any pointers to them*/
void skel_reload(void)
{
	int i;
	for (i = 0; i < countof(skelobjects); i++)
	{
		if (!skelobjects[i].model)
			continue;
		if (skelobjects[i].modelindex && skelobjects[i].world)
			skelobjects[i].model = skelobjects[i].world->Get_CModel(skelobjects[i].world, skelobjects[i].modelindex);
		else
			skelobjects[i].model = NULL;
	}
}

/*destroys all skeletons*/
void skel_reset(world_t *world)
{
	int i;

	for (i = 0; i < countof(skelobjects); i++)
	{
		if (skelobjects[i].world == world)
		{
#ifdef RAGDOLL
			rag_uninstanciate(&skelobjects[i]);
#endif
			skelobjects[i].numbones = 0;
			skelobjects[i].inuse = false;
			skelobjects[i].bonematrix = NULL;
			skelobjects[i].world = NULL;
		}
	}

	while (numskelobjectsused && !skelobjects[numskelobjectsused-1].inuse)
		numskelobjectsused--;
#ifdef RAGDOLL
	rag_flushdolls(false);
#endif
}

/*deletes any skeletons marked for deletion*/
void skel_dodelete(world_t *world)
{
	int skelidx;
	if (!pendingkill)
		return;

	pendingkill = false;
	for (skelidx = 0; skelidx < numskelobjectsused; skelidx++)
	{
		if (skelobjects[skelidx].inuse == 2)
		{
#ifdef RAGDOLL
			rag_uninstanciate(&skelobjects[skelidx]);
#endif
			skelobjects[skelidx].inuse = 0;
		}
	}

	while (numskelobjectsused && !skelobjects[numskelobjectsused-1].inuse)
		numskelobjectsused--;
}

static skelobject_t *skel_create(world_t *world, int bonecount)
{
	unsigned int skelidx;
	//invalid if the bonecount is not set...
	if (bonecount <= 0 || bonecount > MAX_BONES)
		return NULL;

	for (skelidx = 0; skelidx < numskelobjectsused; skelidx++)
	{
		if (!skelobjects[skelidx].inuse && skelobjects[skelidx].numbones == bonecount && skelobjects[skelidx].world == world)
		{
			skelobjects[skelidx].inuse = 1;
			return &skelobjects[skelidx];
		}
	}

	for (skelidx = 0; skelidx <= MAX_SKEL_OBJECTS; skelidx++)
	{
		if (!skelobjects[skelidx].inuse &&
			(!skelobjects[skelidx].numbones || skelobjects[skelidx].numbones == bonecount) &&
			(!skelobjects[skelidx].world || skelobjects[skelidx].world == world))
		{
			if (!skelobjects[skelidx].numbones)
			{
				skelobjects[skelidx].numbones = bonecount;
				skelobjects[skelidx].bonematrix = (float*)PR_AddString(world->progs, "", sizeof(float)*12*bonecount, false);
			}
			skelobjects[skelidx].world = world;
			if (numskelobjectsused <= skelidx)
				numskelobjectsused = skelidx + 1;
			skelobjects[skelidx].modelindex = 0;
			skelobjects[skelidx].model = NULL;
			skelobjects[skelidx].inuse = 1;
			return &skelobjects[skelidx];
		}
	}

	return NULL;
}
static skelobject_t *skel_get(world_t *world, int skelidx)
{
	skelidx--;
	if ((unsigned int)skelidx >= numskelobjectsused)
		return NULL;
	if (skelobjects[skelidx].inuse != 1)
		return NULL;
	return &skelobjects[skelidx];
}

void skel_lookup(world_t *world, int skelidx, framestate_t *fte_restrict out)
{
	skelobject_t *sko = skel_get(world, skelidx);
	if (sko && sko->inuse)
	{
		out->skeltype = sko->type;
		out->bonecount = sko->numbones;
		out->bonestate = sko->bonematrix;
	}
}


void skel_updateentbounds(world_t *w, wedict_t *ent)
{/*
	float radius[MAX_BONES];
	float maxr = 0;
	size_t i, numbones;
	skelobject_t *skel = skel_get(w, ent->xv->skeletonindex);
	galiasbone_t *bones;
	if (!skel)
		return;
	bones = Mod_GetBoneInfo(skel->model, &numbones);
	if (!skel || numbones != skel->numbones)
		return;
	if (skel->type == SKEL_RELATIVE)
	{
		for (i = 0; i < skel->numbones; i++)
		{
			radius[i] = skel->bonematrix[i*12+3]*skel->bonematrix[i*12+3]+skel->bonematrix[i*12+7]*skel->bonematrix[i*12+7]+skel->bonematrix[i*12+11]*skel->bonematrix[i*12+11];
			if (bones[i].parent >= 0)
				radius[i] += radius[bones[i].parent];
			if (maxr < radius[i] + bones[i].radius)
				maxr = radius[i] + bones[i].radius;
		}
		for (i = 0; i < 3; i++)
		{
			if (ent->v->absmin[i] > env->v->origin-maxr)
				ent->v->absmin[i] = env->v->origin-maxr;
			if (ent->v->absmax[i] < env->v->origin+maxr)
				ent->v->absmax[i] = env->v->origin+maxr;
		}
	}*/
}

void QCBUILTIN PF_skel_mmap(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *world = prinst->parms->user;
	int skelidx = G_FLOAT(OFS_PARM0);
	skelobject_t *sko = skel_get(world, skelidx);
	if (!sko || sko->world != world)
		G_INT(OFS_RETURN) = 0;
	else
		G_INT(OFS_RETURN) = (char*)sko->bonematrix - prinst->stringtable;
}

#ifdef RAGDOLL
//may not poke the skeletal object bone data.
static void rag_uninstanciate(skelobject_t *sko)
{
	int i;
	if (!sko->doll)
		return;
	rag_join(sko->world);	//FTESurf Patch 2281
	sko->frozen = false;

	if (!sko->world || !sko->world->rbe)
	{
		sko->numbodies = sko->numjoints = 0;
		Con_Printf(CON_ERROR "ERROR: Uninstanciating ragdoll from invalid world\n");
	}

	//nettest: destroy JOINTS BEFORE BODIES.  The Box3D backend's RagDestroyBody -> b3DestroyBody auto-destroys
	//every joint still attached to that body, so if bodies went first the joint loop below would call
	//b3DestroyJoint on already-freed joint ids -> double-free that corrupts the shared Box3D joint pool (it only
	//faults later, when another live ragdoll's joints in that pool get stepped -> the "crash on 2nd corpse
	//retire" bug).  Joints-first is safe for both backends (ODE tolerates either order; destroying a joint first
	//unhooks it from the bodies so the subsequent body destroy has nothing left to auto-free).
	for (i = 0; i < sko->numjoints; i++)
	{
		sko->world->rbe->RagDestroyJoint(sko->world, &sko->joint[i]);
	}
	BZ_Free(sko->joint);
	sko->joint = NULL;
	sko->numjoints = 0;
#ifdef STATIC_BOX3D
	if (sko->impactwall.body && sko->world && sko->world->rbe)
		sko->world->rbe->RagDestroyBody(sko->world, &sko->impactwall);
	memset(&sko->impactwall, 0, sizeof(sko->impactwall));
#endif

	for (i = 0; i < sko->numbodies; i++)
	{
		sko->world->rbe->RagDestroyBody(sko->world, &sko->body[i].odebody);
	}
	BZ_Free(sko->body);
	sko->body = NULL;
	sko->numbodies = 0;
	sko->interpolate = false;

	sko->doll->uses--;
	sko->doll = NULL;
}
static void rag_scale_origin(float *mat, float scale)
{
	mat[3] *= scale;
	mat[7] *= scale;
	mat[11] *= scale;
}

static void rag_modeltoworld(const float *emat, const float *modelmat, float *result, float scale)
{
	float scaled[12];
	if (scale != 1)
	{
		memcpy(scaled, modelmat, sizeof(scaled));
		rag_scale_origin(scaled, scale);
		modelmat = scaled;
	}
	// The physics backend needs a rigid transform, never a scaled rotation.
	R_ConcatTransforms((void*)emat, (void*)modelmat, (void*)result);
}

static void rag_genbodymatrix(skelobject_t *sko, rbebodyinfo_t *dollbody, float *emat, float *result)
{
	float tmp[12];
	float *bmat;
	int bone = dollbody->bone;
	bmat = sko->bonematrix + bone*12;

	if (dollbody->isoffset)
	{
		//nettest: apply the offset in the bone's LOCAL frame (bmat OUTER) so it points down the bone and
		//rotates rigidly with the body, instead of a fixed MODEL-space translation (relmatrix outer) that
		//only lined up at the spawn pose and detached from the limb once it rotated.  rag_derive mirrors
		//this (inverse on the RIGHT) so genbody<->derive stay exact inverses and the bone still tracks the joint.
		R_ConcatTransforms((void*)bmat, (void*)dollbody->relmatrix, (void*)tmp);
		bmat = tmp;
	}

	rag_modeltoworld(emat, bmat, result, sko->ragscale);

	if (dollbody->orient)
	{
		float peer[12];
		bone = dollbody->orientpeer;
		bmat = sko->bonematrix + bone*12;
		
		R_ConcatTransforms((void*)emat, (void*)bmat, (void*)peer);
	}

	//FIXME: handle biasing it to point away from the parent bone towards an orientation bone
}
static qboolean rag_animate(skelobject_t *sko, doll_t *doll, float *emat)
{
	//drive the various animated bodies to their updated positions
	int i;
	for (i = 0; i < sko->numbodies; i++)
	{
		if (!sko->body[i].animstrength)
			continue;
		rag_genbodymatrix(sko, &doll->body[i], emat, sko->body[i].animmatrix);
	}
	return true;
}
static qboolean rag_instanciate(skelobject_t *sko, doll_t *doll, float *emat, wedict_t *ent, float scale)
{
	int i, count;
	float *bmat;
	float bodymat[12], worldmat[12];
	vec3_t aaa2[3];
	int numbones;
	galiasbone_t *bones = Mod_GetBoneInfo(sko->model, &numbones);
	int bone;
	rbebody_t *body1, *body2;
	rbejointinfo_t *j;
	float *absolutes;
	rag_join(sko->world);	//FTESurf Patch 2281
	if (!bones || numbones != sko->numbones || numbones != doll->numbones)
		return false;

	// Track the initialized prefix so failure cannot destroy unread body handles.
	sko->numbodies = 0;
	sko->body = BZ_Malloc(sizeof(*sko->body) * doll->numbodies);
	sko->doll = doll;
	doll->uses++;
	sko->numanimated = 0;
	sko->ragscale = scale;

	absolutes = alloca(sizeof(float) * 12 * numbones);
	for (i = 0; i < numbones; i++)
		Matrix3x4_Invert_Simple(bones[i].inverse, absolutes + 12*i);
	// -1 is the skin pose; frame 0 is a real pose. A loader that only
	// exposes an absolute animation may return no relatives. Keep the skin
	// matrices in that case rather than passing uninitialized data to physics.
	if (doll->refanim >= 0)
	{
		framestate_t fstate = {0};
		float *pose = alloca(sizeof(float) * 12 * numbones);
		fstate.g[FS_REG].frame[0] = doll->refanim;
		fstate.g[FS_REG].frametime[0] = doll->refanimtime;
		fstate.g[FS_REG].lerpweight[0] = 1;
		fstate.g[FS_REG].endbone = numbones;

		count = Mod_GetBoneRelations(sko->model, 0, numbones, bones, &fstate, pose);
		if (count == numbones)
		{
			for (i = 0; i < numbones; i++)
				if (bones[i].parent >= 0)
					R_ConcatTransforms((void*)(absolutes+12*bones[i].parent), (void*)(pose+12*i), (void*)(absolutes+12*i));
				else
					memcpy(absolutes+12*i, pose+12*i, sizeof(float)*12);
		}
		else
			Con_DPrintf("ragdoll %s: incomplete reference animation, using skin pose\n", doll->name);
	}

	for (i = 0; i < doll->numbodies; i++)
	{
		rbebodyinfo_t info = doll->body[i];
		memset(&sko->body[i], 0, sizeof(sko->body[i]));
		sko->numbodies = i + 1;

		sko->body[i].animstrength = doll->body[i].animate;
		if (sko->body[i].animstrength)
			sko->numanimated++;

		//spawn the body in the base pose, so we can add joints etc (also ignoring the entity matrix, we'll fix all that up later).
		if (doll->spawnatcur)	//nettest: bake at the entity's CURRENT skeleton pose (= the death pose cloned in) instead of the reference pose
			memcpy(bodymat, sko->bonematrix + 12*doll->body[i].bone, sizeof(float)*12);
		else
			memcpy(bodymat, absolutes+12*doll->body[i].bone, sizeof(float)*12);
		//nettest: apply the body's bone-local offset HERE (same bmat*relmatrix the re-pose loop below uses) so
		//the joints get baked against the ALREADY-offset bodies.  Without this the joint local frames are baked
		//at the un-offset bone and the re-pose then slides every anchor by the offset => joints anchor at the
		//box CENTRE (a shared elbow/knee pivot even splits into two divergent anchors = "very floppy").  At
		//re-pose the R cancels its own inverse, so each anchor lands back at the pivot bone (box proximal end),
		//identical to the working no-offset joint formula.  (After the if/else so the bind-pose fallback is covered.)
		if (doll->body[i].isoffset)
		{
			float otmp[12];
			R_ConcatTransforms((void*)bodymat, (void*)doll->body[i].relmatrix, (void*)otmp);
			memcpy(bodymat, otmp, sizeof(float)*12);
		}
		rag_scale_origin(bodymat, scale);
		VectorScale(info.dimensions, scale, info.dimensions);
		if (!sko->world->rbe->RagCreateBody(sko->world, &sko->body[i].odebody, &info, bodymat, ent))
			goto fail;
	}
	sko->numjoints = doll->numjoints;
	sko->joint = BZ_Malloc(sizeof(*sko->joint) * sko->numjoints);
	memset(sko->joint, 0, sizeof(*sko->joint) * sko->numjoints);
	for(i = 0; i < sko->numjoints; i++)
	{
		rbejointinfo_t info;
		j = &doll->joint[i];
		body1 = j->body1>=0?&sko->body[j->body1].odebody:NULL;
		body2 = j->body2>=0?&sko->body[j->body2].odebody:NULL;

		bone = j->bonepivot;
		bmat = sko->bonematrix + bone*12;

		if (doll->spawnatcur)	//nettest: anchor at the entity's CURRENT pose pivot bone (bmat == sko->bonematrix + bone*12), matching where the bodies were baked
			memcpy(worldmat, bmat, sizeof(float)*12);
		else
			memcpy(worldmat, absolutes+12*bone, sizeof(float)*12);
		aaa2[0][0] = worldmat[3] * scale;
		aaa2[0][1] = worldmat[7] * scale;
		aaa2[0][2] = worldmat[11] * scale;
		//nettest: rotate the authored MODEL-space joint axis by the pivot bone's REFERENCE->bake-pose rotation, so
		//it stays perpendicular to the limb (correct flex plane) at ANY spawn pose - not just the reference T-pose.
		//delta = worldmat * inv(absolutes[pivot]); worldmat is the bake-pose pivot matrix (== absolutes for
		//`spawnpose reference` => delta is IDENTITY => the authored axis is UNCHANGED, so ref-mode dolls keep their
		//tuned behaviour; == the current/death pose for `spawnpose current` => the axis tracks the bone).
		if (doll->spawnatcur)
		{
			float invref[12], delta[12];
			vec3_t ax;
			Matrix3x4_Invert_Simple((void*)(absolutes+12*bone), invref);
			R_ConcatTransforms((void*)worldmat, (void*)invref, (void*)delta);
			Matrix3x4_RM_Transform3x3(delta, j->axis,  ax); VectorNormalize2(ax, aaa2[1]);
			Matrix3x4_RM_Transform3x3(delta, j->axis2, ax); VectorNormalize2(ax, aaa2[2]);
		}
		else
		{
			VectorNormalize2(j->axis, aaa2[1]);
			VectorNormalize2(j->axis2, aaa2[2]);
		}

		info = *j;
		if (info.type == JOINTTYPE_SLIDER)
		{
			info.LoStop *= scale;
			info.HiStop *= scale;
			info.Vel *= scale;
		}
		sko->world->rbe->RagCreateJoint(sko->world, &sko->joint[i], &info, body1, body2, aaa2);
		sko->world->rbe->RagEnableJoint(&sko->joint[i], j->startenabled);
	}

	//now the joints have all their various properties, move the bones to their real positions.
	//this might result in the body flying across the room...
	for (i = 0; i < sko->numbodies; i++)
	{
		if (doll->spawnatref)
		{
			//nettest: keep the body AT the reference pose (just transformed into world space by emat), instead of
			//re-posing it to the entity's current anim (sko->bonematrix).  The joints + spring were baked with the
			//bodies at `absolutes`; moving both bodies of a joint by the SAME emat keeps their anchors coincident,
			//so there is NO initial joint-yank collapse (the "scrunch into the pelvis" transient).  Apply the same
			//bone-local offset the create loop used (:1333) so the offset limbs match their baked joints.
			const float *ref = absolutes + 12*doll->body[i].bone;
			float offset[12];
			if (doll->body[i].isoffset)
			{
				R_ConcatTransforms((void*)ref, (void*)doll->body[i].relmatrix, (void*)offset);
				ref = offset;
			}
			rag_modeltoworld(emat, ref, bodymat, scale);
		}
		else
			rag_genbodymatrix(sko, &doll->body[i], emat, bodymat);
		if (!sko->world->rbe->RagMatrixToBody(&sko->body[i].odebody, bodymat))
			goto fail;
	}

	//nettest: seed a LIMP ragdoll with the spawning entity's momentum so it can be THROWN.  This MUST run
	//after the re-pose loop above (RagMatrixToBody just zeroed every body's velocity); a limp (animate 0)
	//body is never re-posed again, so this sticks (animated bodies get re-zeroed next frame by
	//rag_doallanimations, which is correct).  The model auto-path passes ent==NULL -> skipped.  avelocity is
	//QC deg/s Euler; remap to physics rad/s spin axes once here (backend setter is a dumb primitive).
	if (ent && sko->world->rbe->RagSetBodyVelocity &&
	    (ent->v->velocity[0] || ent->v->velocity[1] || ent->v->velocity[2] ||
	     ent->v->avelocity[0] || ent->v->avelocity[1] || ent->v->avelocity[2]))
	{
		vec3_t avel;		//DEG2RAD isn't in scope here (mathlib.c-local); M_PI is (mathlib.h)
		avel[0] = ent->v->avelocity[PITCH] * (M_PI/180.0);
		avel[1] = ent->v->avelocity[ROLL]  * (M_PI/180.0);
		avel[2] = ent->v->avelocity[YAW]   * (M_PI/180.0);
		for (i = 0; i < sko->numbodies; i++)
			sko->world->rbe->RagSetBodyVelocity(sko->world, &sko->body[i].odebody, ent->v->velocity, avel);
	}

	sko->doll->numdefaultanimated = sko->numanimated;
	return true;

fail:
	rag_uninstanciate(sko);
	sko->numanimated = 0;
	return false;
}

void CLQ1_AddOrientedCube(shader_t *shader, vec3_t mins, vec3_t maxs, float *matrix, float r, float g, float b, float a);
void CLQ1_AddOrientedCylinder(shader_t *shader, float radius, float height, qboolean capsule, float *matrix, float r, float g, float b, float a);
void CLQ1_DrawLine(shader_t *shader, vec3_t v1, vec3_t v2, float r, float g, float b, float a);
static qboolean rag_validrotation(const float *mat)
{
	vec3_t x, y, z, cross;
	int i;
	for (i = 0; i < 12; i++)
		if (!isfinite(mat[i]))
			return false;
	VectorSet(x, mat[0], mat[4], mat[8]);
	VectorSet(y, mat[1], mat[5], mat[9]);
	VectorSet(z, mat[2], mat[6], mat[10]);
	CrossProduct(x, y, cross);
	return DotProduct(cross, z) > 0.1f;
}

#if defined(HAVE_CLIENT) && defined(CSQC_DAT)
extern float csqc_ragdoll_fraction;

// Sample on the main thread after joining the last batch. The worker may
// touch physics bodies but must never query the map's contents callback.
static void rag_water(skelobject_t *sko)
{
#ifdef STATIC_BOX3D
	extern void Box3D_RagWater(world_t *, rbebody_t *, qboolean *, float *);
	unsigned int i;
	if (!sko->water)
		return;
	for (i = 0; i < sko->numbodies; ++i)
	{
		body_t *b = &sko->body[i];
		Box3D_RagWater(sko->world, &b->odebody, &b->submerged, &b->drydamping);
	}
#endif
}

// Opt-in, render-only history: retain the pose at the start of the latest
// fixed CSQC tick, even when several physics ticks run in one render frame.
void rag_captureinterpolation(world_t *world)
{
	int i;
	unsigned int j;
	rag_join(world);	//FTESurf Patch 2281
	for (i = 0; i < numskelobjectsused; i++)
	{
		skelobject_t *sko = &skelobjects[i];
		if (sko->world != world || !sko->interpolate || !sko->doll || sko->frozen)
			continue;
		rag_water(sko);
		for (j = 0; j < sko->numbodies; j++)
		{
			body_t *body = &sko->body[j];
			world->rbe->RagMatrixFromBody(world, &body->odebody, body->previous);
			body->previous_valid = rag_validrotation(body->previous);
		}
	}
}

//FTESurf Patch 2281: with the steps on a worker thread, CSQC_RagKick lists the bodies here on the main
//thread and the worker captures them just before its batch's last step, where rag_captureinterpolation
//ran before every step. Freeing a listed doll joins the worker first (rag_uninstanciate). One list, for
//the client world only: its only caller is CSQC_RagKick.
static body_t **rag_capturebodies;
static size_t rag_capturecount, rag_capturemax;
void rag_capturelist(world_t *world)
{
	int i;
	unsigned int j;
	rag_join(world);
	rag_capturecount = 0;
	for (i = 0; i < numskelobjectsused; i++)
	{
		skelobject_t *sko = &skelobjects[i];
		if (sko->world != world || !sko->interpolate || !sko->doll || sko->frozen)
			continue;
		rag_water(sko);
		for (j = 0; j < sko->numbodies; j++)
		{
			if (rag_capturecount == rag_capturemax)
			{
				rag_capturemax = rag_capturemax ? rag_capturemax * 2 : 256;
				rag_capturebodies = BZ_Realloc(rag_capturebodies, sizeof(*rag_capturebodies) * rag_capturemax);
			}
			rag_capturebodies[rag_capturecount++] = &sko->body[j];
		}
	}
}
void rag_capturelisted(world_t *world)	//the worker thread: the listed bodies and the physics world only
{
	size_t k;
	for (k = 0; k < rag_capturecount; k++)
	{
		body_t *body = rag_capturebodies[k];
		world->rbe->RagMatrixFromBody(world, &body->odebody, body->previous);
		body->previous_valid = rag_validrotation(body->previous);
	}
}

static void rag_interpolate_body(const body_t *body, float *mat)
{
	// Reuse the engine's rotation conversion, but never use its packed
	// position (a ragdoll's world translation need not fit a network bone).
	short packed[7];
	vec4_t from, to, rot;
	vec3_t pos, scale = {1, 1, 1};
	float f = csqc_ragdoll_fraction, invlen;
	int i;
	if (!body->previous_valid || f >= 1)
		return;
	if (f <= 0)
	{
		memcpy(mat, body->previous, sizeof(body->previous));
		return;
	}
	Bones_To_PosQuat4(1, body->previous, packed);
	for (i = 0; i < 4; i++) from[i] = packed[i+3] / 32767.0f;
	Bones_To_PosQuat4(1, mat, packed);
	for (i = 0; i < 4; i++) to[i] = packed[i+3] / 32767.0f;
	QuaternionSlerp(from, to, f, rot);
	invlen = 1.0f / sqrtf(rot[0]*rot[0] + rot[1]*rot[1] + rot[2]*rot[2] + rot[3]*rot[3]);
	for (i = 0; i < 4; i++) rot[i] *= invlen;
	for (i = 0; i < 3; i++)
		pos[i] = body->previous[4*i+3] + f * (mat[4*i+3] - body->previous[4*i+3]);
	GenMatrixPosQuat4Scale(pos, rot, scale, mat);
}
#endif

static qboolean rag_derive(skelobject_t *sko, skelobject_t *asko, float *emat)
{
	doll_t *doll = sko->doll;
	float *bmat = sko->bonematrix;
	float *amat = asko?asko->bonematrix:NULL;
	int numbones;
	galiasbone_t *bones = Mod_GetBoneInfo(sko->model, &numbones);
	int i;
	float invemat[12];
	float bodymat[12], rel[12];

	rag_join(sko->world);	//FTESurf Patch 2281
	if (!bones || numbones != sko->numbones || (asko && asko->numbones != numbones))
		return false;
	Matrix3x4_Invert(emat, invemat);

#ifndef SERVERONLY
	if (doll->drawn || r_showragdoll.ival)	//nettest: r_showragdoll force-enables the whole debug block
	{
		float rad;
		vec3_t mins, maxs, dims;
		shader_t *debugshader = NULL;
		shader_t *lineshader = NULL;
		vec3_t start, end;
		for (i = 0; i < sko->numbodies; i++)
		{
			if (!doll->body[i].draw && !r_showragdoll.ival)	//nettest: r_showragdoll draws all bodies
				continue;

			if (!debugshader)
				debugshader = R_RegisterShader("boneshader", SUF_NONE,
					"{\n"
					"polygonoffset\n"
					"{\n"
					"map $whiteimage\n"
					"blendfunc add\n"
					"nodepthtest\n"		//nettest: draw ragdoll debug ON TOP of the mesh (r_showragdoll)
					"rgbgen vertex\n"
					"alphagen vertex\n"
					"}\n"
					"}\n");
			
			sko->world->rbe->RagMatrixFromBody(sko->world, &sko->body[i].odebody, bodymat);

			VectorScale(doll->body[i].dimensions, sko->ragscale, dims);
			switch(doll->body[i].geomshape)
			{
			default:
			case GEOMTYPE_BOX:
				VectorScale(dims, -0.5, mins);
				VectorScale(dims, 0.5, maxs);
				CLQ1_AddOrientedCube(debugshader, mins, maxs, bodymat, 0.2, 0.2, 0.2, 1);
				break;
			case GEOMTYPE_CYLINDER:
				rad = (dims[0] + dims[1])*0.5;
				CLQ1_AddOrientedCylinder(debugshader, rad, dims[2], false, bodymat, 0.2, 0.2, 0.2, 1);
				break;
			case GEOMTYPE_CAPSULE:
				rad = (dims[0] + dims[1])*0.5;
				CLQ1_AddOrientedCylinder(debugshader, rad, dims[2], true, bodymat, 0.2, 0.2, 0.2, 1);
				break;
			case GEOMTYPE_SPHERE:
				rad = (dims[0] + dims[1] + dims[2])/3;
				CLQ1_AddOrientedCylinder(debugshader, rad, rad, true, bodymat, 0.2, 0.2, 0.2, 1);
				break;
			}
		}
		mins[0] = mins[1] = mins[2] = -1;
		maxs[0] = maxs[1] = maxs[2] = 1;
		for (i = 0; i < doll->numjoints; i++)
		{
			if (!doll->joint[i].draw && !r_showragdoll.ival)	//nettest: r_showragdoll draws all joint anchors
				continue;
			sko->world->rbe->RagMatrixFromJoint(&sko->joint[i], &doll->joint[i], bodymat);
	//		CLQ1_AddOrientedCube(debugshader, mins, maxs, bodymat, 0, 0.2, 0, 1);

			if (!lineshader)
				lineshader = R_RegisterShader("lineshader", SUF_NONE,
					"{\n"
					"polygonoffset\n"
					"{\n"
					"map $whiteimage\n"
					"blendfunc add\n"
					"nodepthtest\n"		//nettest: draw ragdoll debug ON TOP of the mesh (r_showragdoll)
					"rgbgen vertex\n"
					"alphagen vertex\n"
					"}\n"
					"}\n");
			start[0] = bodymat[3];
			start[1] = bodymat[7];
			start[2] = bodymat[11];
			end[0] = bodymat[3] + bodymat[8]*4;
			end[1] = bodymat[7] + bodymat[9]*4;
			end[2] = bodymat[11] + bodymat[10]*4;
			CLQ1_DrawLine(lineshader, start, end, 0, 1, 1, 1);
			start[0] = bodymat[3] + bodymat[4]*-2;
			start[1] = bodymat[7] + bodymat[5]*-2;
			start[2] = bodymat[11] + bodymat[6]*-2;
			end[0] = bodymat[3] + bodymat[4]*2;
			end[1] = bodymat[7] + bodymat[5]*2;
			end[2] = bodymat[11] + bodymat[6]*2;
			CLQ1_DrawLine(lineshader, start, end, 1, 1, 0, 1);
		}
	}
#endif
	for (i = 0; i < doll->numbones; i++)
	{
		if (doll->bone[i].bodyidx >= 0)
		{
			//bones with a body are given an absolute pose matching that body.
			sko->world->rbe->RagMatrixFromBody(sko->world, &sko->body[doll->bone[i].bodyidx].odebody, bodymat);
			if (!rag_validrotation(bodymat))
				return false;
#if defined(HAVE_CLIENT) && defined(CSQC_DAT)
			if (sko->interpolate)
				rag_interpolate_body(&sko->body[doll->bone[i].bodyidx], bodymat);
#endif
			// Return to unscaled model units before undoing the bone-local offset.
			R_ConcatTransforms((void*)invemat, (void*)bodymat, (void*)rel);
			rag_scale_origin(rel, 1 / sko->ragscale);
			if (doll->body[doll->bone[i].bodyidx].isoffset)
				R_ConcatTransforms((void*)rel, (void*)doll->body[doll->bone[i].bodyidx].inverserelmatrix, (void*)(bmat+i*12));
			else
				memcpy(bmat+i*12, rel, sizeof(rel));
		}
		else if (amat)	//FIXME: don't do this when the bone has an unanimated child body.
		{
			//this bone has no joint object, use the anim sko's relative pose info instead
			if (bones[i].parent >= 0)
				R_ConcatTransforms((void*)(bmat + bones[i].parent*12), (void*)((float*)amat+i*12), (void*)((float*)bmat+i*12));
			else
				memcpy((void*)((float*)bmat+i*12), (void*)((float*)amat+i*12), sizeof(float)*12);
		}
		else
		{
			//copy from the base pose
			Matrix3x4_Invert_Simple(bones[i].inverse, bodymat);
			//that's the absolute pose...
			if (bones[i].parent >= 0)
			{
				R_ConcatTransforms((void*)(bones[bones[i].parent].inverse), (void*)bodymat, (void*)rel);
				R_ConcatTransforms((void*)(bmat + bones[i].parent*12), (void*)rel, (void*)((float*)bmat+i*12));
			}
			else
			{
				//its all absolute when its the root.
				memcpy((void*)((float*)bmat+i*12), bodymat, sizeof(float)*12);
			}
		}
		if (!rag_validrotation(bmat + i*12))
			return false;
	}

	//if it wasn't before, it definitely is now.
	sko->type = SKEL_ABSOLUTE;
	return true;
}

//called each physics frame to update the body velocities for animation
void rag_doallanimations(world_t *world)
{
	int i, j;
	doll_t *doll;
	skelobject_t *sko;
	rag_join(world);	//FTESurf Patch 2281
	for (i = 0; i < numskelobjectsused; i++)
	{
		sko = &skelobjects[i];
		if (sko->world != world)
			continue;
		doll = sko->doll;
		if (!doll || !sko->numanimated)
			continue;

		for (j = 0; j < sko->numbodies; j++)
		{
			if (!sko->body[j].animstrength)
				continue;
			sko->world->rbe->RagMatrixToBody(&sko->body[j].odebody, sko->body[j].animmatrix);
		}
	}
}

#ifndef SERVERONLY
void rag_removedeltaent(lerpents_t *le)
{
	extern world_t csqc_world;
	int skelidx = le->skeletalobject;
	skelobject_t *skelobj;

	if (!skelidx)
		return;
	le->skeletalobject = 0;

	skelobj = skel_get(&csqc_world, skelidx);
	if (skelobj)
	{
		skelobj->inuse = 2;	//2 means don't reuse yet.
		skelobj->modelindex = 0;
		skelobj->model = NULL;
		pendingkill = true;
	}
}

//we received some pos+quat data from the network
//store it into some skeletal object associated with the entity for the renderer to use as needed
void rag_lerpdeltaent(lerpents_t *le, unsigned int bonecount, short *newstate, float frac, short *oldstate)
{
	extern world_t csqc_world;
	int i;
	float sc;
	vec3_t pos;
	vec4_t quat, quat1, quat2;
	vec3_t scale = {1,1,1};
	skelobject_t *sko;
	if (le->skeletalobject)
	{
		sko = skel_get(&csqc_world, le->skeletalobject);
		if (sko->numbones != bonecount)
		{	//unusable, discard it and create a new one.
			sko->inuse = 2;	//2 means don't reuse yet.
			sko->modelindex = 0;
			sko->model = NULL;
			pendingkill = true;
			sko = NULL;
		}
	}
	else
		sko = NULL;

	if (!sko || sko->inuse != 1)
	{
		sko = skel_create(&csqc_world, bonecount);
		if (!sko)
			return;	//couldn't get one, ran out of memory or something?
		sko->modelindex = 0;
		sko->model = NULL;
		sko->type = SKEL_RELATIVE;
		le->skeletalobject = (sko - skelobjects) + 1;
	}

	if (!newstate)
	{	//shouldn't happen
		Con_Printf("invalid networked bone state\n");
		rag_removedeltaent(le);
		return;
	}
	if (frac == 1 || !oldstate)
	{
		for (i = 0; i < bonecount; i++, newstate += 7)
		{
			sc = (newstate[6] > 0)?-1.0/32767:1.0/32767;
			VectorScale(newstate, 1.0/64, pos);
			Vector4Scale(newstate+3, sc, quat);
			GenMatrixPosQuat4Scale(pos, quat, scale, sko->bonematrix+i*12);
		}
	}
	else
	{
		for (i = 0; i < bonecount; i++, oldstate += 7, newstate += 7)
		{	//this is annoying because of the quat sign
			sc = 1.0/64 * (1-frac);
			VectorScale(oldstate, sc, pos);
			sc = (oldstate[6] > 0)?-1.0/32767:1.0/32767;
			Vector4Scale(oldstate+3, sc, quat1);

			sc = 1.0/64 * frac;
			VectorMA(pos, sc, newstate, pos);
			sc = (newstate[6] > 0)?-1.0/32767:1.0/32767;
			Vector4Scale(newstate+3, sc, quat2);

			QuaternionSlerp(quat1, quat2, frac, quat);

			GenMatrixPosQuat4Scale(pos, quat, scale, sko->bonematrix+i*12);
		}
	}
}

void rag_updatedeltaent(world_t *w, entity_t *ent, lerpents_t *le)
{
	model_t *mod = ent->model;
	skelobject_t *sko;
	float emat[12];
	skelobject_t skorel = {0};
	float relmat[MAX_BONES*12];
	skorel.bonematrix = relmat;
	skorel.type = SKEL_RELATIVE;

	if (mod->dollinfo)
	{
		if (!w->rbe)
			return;

		if (!le->skeletalobject)
		{
			sko = skel_create(w, Mod_GetNumBones(mod, false));
			if (!sko)
				return;	//couldn't get one, ran out of memory or something?
			sko->modelindex = 0;
			sko->model = mod;
			sko->type = SKEL_RELATIVE;
			le->skeletalobject = (sko - skelobjects) + 1;
		}
		else
		{
			sko = skel_get(w, le->skeletalobject);
			if (!sko)
			{
				le->skeletalobject = 0;
				return;	//couldn't get one, ran out of memory or something?
			}
		}

		skorel.numbones = sko->numbones;

		//FIXME: provide some way for the animation to auto-trigger ragdoll (so framegroups can work automagically)
		if ((ent->framestate.g[FS_REG].frame[0] & 0x8000) || (ent->framestate.g[FS_REG].frame[1] & 0x8000))
			sko->numanimated = 0;
		else if (sko->doll)
			sko->numanimated = sko->doll->numdefaultanimated;
		Mod_GetBoneRelations(mod, 0, skorel.numbones, NULL, &ent->framestate, skorel.bonematrix);
		skorel.modelindex = sko->modelindex;
		skorel.model = sko->model;
		if (sko->numanimated || sko->doll != mod->dollinfo)
		{
//			sko->type = SKEL_ABSOLUTE;
//			Alias_ForceConvertBoneData(skorel.type, skorel.bonematrix, skorel.numbones, bones, sko->type, sko->bonematrix, sko->numbones);
			skel_copy_toabs(sko, &skorel, 0, sko->numbones);
		}

		bonemat_fromaxisorg(emat, ent->axis, ent->origin);

		if (sko->doll != mod->dollinfo)
		{
			rag_uninstanciate(sko);
			if (!rag_instanciate(sko, mod->dollinfo, emat, NULL, 1))
				return;
		}
		if (sko->numanimated)
			rag_animate(sko, sko->doll, emat);

		if (!rag_derive(sko, sko->numanimated?&skorel:NULL, emat))
		{
			rag_removedeltaent(le);
			return;
		}

		ent->framestate.bonestate = sko->bonematrix;
		ent->framestate.bonecount = sko->numbones;
		ent->framestate.skeltype = sko->type;
	}
	else if (le->skeletalobject)
	{
		sko = skel_get(w, le->skeletalobject);
		if (!sko)
		{
			le->skeletalobject = 0;
			return;	//couldn't get one, ran out of memory or something?
		}

		ent->framestate.bonestate = sko->bonematrix;
		ent->framestate.bonecount = sko->numbones;
		ent->framestate.skeltype = sko->type;
	}
}
#endif
#endif
#endif

#ifdef SKELETALOBJECTS
//update a skeletal object to track its ragdoll/apply a ragdoll to a skeletal object.
static void skel_ragedit(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals, qboolean scaled)
{
#ifdef RAGDOLL
	world_t *w = prinst->parms->user;
	wedict_t *wed = (wedict_t*)G_EDICT(prinst, OFS_PARM0);
	const char *ragname = PR_GetStringOfs(prinst, OFS_PARM1);
	int parentskel = G_FLOAT(OFS_PARM2);
	int skelidx;
	skelobject_t *sko, *psko;
	doll_t *doll;
	float emat[12];
	qboolean interpolate = false;
#if defined(STATIC_BOX3D) && defined(HAVE_CLIENT) && defined(CSQC_DAT)
	qboolean water = false;
#endif
	float scale = scaled && wed->xv->scale != 0 ? wed->xv->scale : 1;

	pvec3_t d[3], a;
	rag_join(w);	//FTESurf Patch 2281
	G_FLOAT(OFS_RETURN) = 0;
	if (!(scale >= 0.5f && scale <= 2.0f))
		return;
	//fixme: respond to renderflags&USEAXIS?
	a[0] = wed->v->angles[0] * r_meshpitch.value; /*mod_alias bug*/
	a[1] = wed->v->angles[1];
	a[2] = wed->v->angles[2] * r_meshroll.value; /*hexen2 bug*/
	AngleVectors(a, d[0], d[1], d[2]);
	bonemat_fromqcvectors(emat, d[0], d[1], d[2], wed->v->origin);
	skelidx = wed->xv->skeletonindex;

	//the parent skeletal object must be relative, if specified.
	psko = skel_get(w, parentskel);
	if (psko && psko->type != SKEL_RELATIVE)
		return;

	sko = skel_get(w, skelidx);
	if (!sko)
	{
		Con_DPrintf("PF_skel_ragedit: invalid skeletal object\n");
		return;
	}
	rag_join(sko->world);	//FTESurf Patch 2281: skel_get does not check the slot is this VM's

	if (!sko->world->rbe)
	{
		Con_DPrintf("PF_skel_ragedit: rigid body system not enabled\n");
		return;
	}

	if (sko->doll)	//use the current doll
		doll = sko->doll;
	else if (sko->model) //
		doll = sko->model->dollinfo;
	else
		doll = NULL;

	if (*ragname)
	{
		char *cmd;

		ragname = Cmd_TokenizeString(ragname, false, false);
		cmd = Cmd_Argv(0);
		// Loading a new .doll tokenizes its lines and replaces Cmd_Argv.
		interpolate = (!stricmp(cmd, "doll") && !stricmp(Cmd_Argv(2), "interp")) ||
			(!stricmp(cmd, "dollsource") && !stricmp(Cmd_Argv(1), "interp"));
#if defined(STATIC_BOX3D) && defined(HAVE_CLIENT) && defined(CSQC_DAT)
		water = interpolate && !stricmp(cmd, "doll") && !stricmp(Cmd_Argv(3), "water");
#endif
		if (!stricmp(cmd, "still"))
		{
			// Compare actual consecutive physics poses, not interpolated render
			// poses. QC requires a continuous quiet period before keeping a pose.
			int i, k;
			if (!sko->doll || !sko->interpolate || !sko->numbodies)
				return;
			for (i = 0; i < sko->numbodies; i++)
			{
				body_t *body = &sko->body[i];
				float now[12], move = 0, turn = 0, delta;
				if (!body->previous_valid)
					return;
				w->rbe->RagMatrixFromBody(w, &body->odebody, now);
				if (!rag_validrotation(now))
					return;
				for (k = 0; k < 12; k++)
				{
					delta = now[k] - body->previous[k];
					if (k % 4 == 3) move += delta * delta;
					else turn += delta * delta;
				}
				if (move > 0.04f*0.04f || turn > 0.006f*0.006f)
					return;
			}
			G_FLOAT(OFS_RETURN) = 1;
			return;
		}
		if (!stricmp(cmd, "enablejoint"))
		{
			int idx;
			int enable = atoi(Cmd_Argv(2));
			if (!sko->doll)
			{
				skel_copy_toabs(sko, psko?psko:sko, 0, sko->numbones);
				if (!doll || !rag_instanciate(sko, doll, emat, wed, scale))
				{
					Con_Printf("enablejoint: doll not instanciated yet\n");
					return;
				}
			}
			idx = rag_finddolljoint(sko->doll, Cmd_Argv(1));
	
			if (idx >= 0)
			{
				sko->world->rbe->RagEnableJoint(&sko->joint[idx], enable);
				G_FLOAT(OFS_RETURN) = 1;
			}
			else
			{
				Con_Printf("enablejoint: %s is not defined as a ragdoll joint\n", Cmd_Argv(1));
				G_FLOAT(OFS_RETURN) = 0;
			}
			return;
		}
#if defined(STATIC_BOX3D) && defined(HAVE_CLIENT) && defined(CSQC_DAT)
		else if (!stricmp(cmd, "impactwall"))
		{
			extern world_t csqc_world;
			extern qboolean Box3D_ImpactWall(world_t *, rbebody_t *, rbebody_t *, vec3_t, vec3_t, float, float);
			vec3_t hit, normal, delta;
			float halfwidth;
			int i;
			if (w != &csqc_world || sko->world != w || !sko->doll || !sko->numbodies || !sko->interpolate || Cmd_Argc() != 8)
				return;
			for (i = 0; i < 3; ++i)
			{
				hit[i] = atof(Cmd_Argv(1+i));
				normal[i] = atof(Cmd_Argv(4+i));
				delta[i] = hit[i] - wed->v->origin[i];
			}
			halfwidth = atof(Cmd_Argv(7));
			if (!(halfwidth >= 4 && halfwidth <= 64) || !(DotProduct(delta,delta) <= 128*128) ||
				!(fabs(DotProduct(normal,normal)-1) < 0.01f) || !(fabs(normal[2]) < 0.25f))
				return;
			VectorNormalize(normal);
			G_FLOAT(OFS_RETURN) = Box3D_ImpactWall(w, &sko->body[0].odebody, &sko->impactwall,
				hit, normal, halfwidth, sko->ragscale);
			return;
		}
#endif
		//nettest: shove a RUNNING doll's bodies (bullets / gravity-gun / throw).  Wraps the backend
		//RagSetBodyVelocity (both box3d+ode implement it; guarded like rag_instanciate's throw-seed).
		//`impulse <vx vy vz>`            = set EVERY body's velocity (whole-doll drag/fling).
		//`impulsebody <name> <vx vy vz> [wx wy wz]` = seed one body, angular rate in world rad/s.
		else if (!stricmp(cmd, "impulse"))
		{
			vec3_t v, av = {0,0,0};
			int i;
			v[0] = atof(Cmd_Argv(1)); v[1] = atof(Cmd_Argv(2)); v[2] = atof(Cmd_Argv(3));
			if (sko->doll && sko->world->rbe->RagSetBodyVelocity)
				for (i = 0; i < sko->numbodies; i++)
					sko->world->rbe->RagSetBodyVelocity(sko->world, &sko->body[i].odebody, v, av);
			G_FLOAT(OFS_RETURN) = (sko->doll != NULL);
			return;
		}
		else if (!stricmp(cmd, "impulsebody"))
		{
			vec3_t v, av = {0,0,0};
			int body = sko->doll ? rag_finddollbody(sko->doll, Cmd_Argv(1)) : -1;
			v[0] = atof(Cmd_Argv(2)); v[1] = atof(Cmd_Argv(3)); v[2] = atof(Cmd_Argv(4));
			if (Cmd_Argc() == 8)
			{
				av[0] = atof(Cmd_Argv(5)); av[1] = atof(Cmd_Argv(6)); av[2] = atof(Cmd_Argv(7));
				if (!isfinite(av[0]) || !isfinite(av[1]) || !isfinite(av[2]))
					return;
			}
			if (!isfinite(v[0]) || !isfinite(v[1]) || !isfinite(v[2]))
				return;
			if (body >= 0 && sko->world->rbe->RagSetBodyVelocity)
				sko->world->rbe->RagSetBodyVelocity(sko->world, &sko->body[body].odebody, v, av);
			G_FLOAT(OFS_RETURN) = (body >= 0);
			return;
		}
		//FTESurf Patch 2273: `sleep` = put a settled doll to sleep now. Touching ragdoll springs can keep
		//a pile above the backend's own sleep speed forever; a contact from an awake body still wakes it.
		else if (!stricmp(cmd, "sleep"))
		{
			int i;
			if (!sko->doll || !sko->world->rbe->RagSetBodyAwake)
				return;
			for (i = 0; i < sko->numbodies; i++)
				sko->world->rbe->RagSetBodyAwake(sko->world, &sko->body[i].odebody, false);
			G_FLOAT(OFS_RETURN) = 1;
			return;
		}
		//FTESurf Patch 2279: `freeze` = turn a settled doll's bodies static for good. Others still land on
		//it, but a new crash no longer wakes it, so it costs nothing while the newer bodies settle.
		else if (!stricmp(cmd, "freeze"))
		{
			int i;
			if (!sko->doll || !sko->world->rbe->RagSetBodyStatic)
				return;
			for (i = 0; i < sko->numbodies; i++)
				sko->world->rbe->RagSetBodyStatic(sko->world, &sko->body[i].odebody);
			sko->frozen = true;	//FTESurf Patch 2281: rag_captureinterpolation skips it
			G_FLOAT(OFS_RETURN) = 1;
			return;
		}
		else if (!stricmp(cmd, "animatebody"))
		{
			int body;
			float strength = atof(Cmd_Argv(2));
			if (!sko->doll)
			{
				skel_copy_toabs(sko, psko?psko:sko, 0, sko->numbones);
				if (!doll || !rag_instanciate(sko, doll, emat, wed, scale))
				{
					Con_Printf("animatebody: doll not instanciated yet\n");
					return;
				}
			}	
			body = rag_finddollbody(sko->doll, Cmd_Argv(1));
			if (body >= 0)
			{
				if (sko->body[body].animstrength)
					sko->numanimated--;
				sko->body[body].animstrength = strength;
				if (sko->body[body].animstrength)
					sko->numanimated++;
			}
			else
				Con_Printf("animatebody: %s is not defined as a ragdoll body\n", Cmd_Argv(1));
			G_FLOAT(OFS_RETURN) = sko->numanimated;
			return;
		}
		else if (!stricmp(cmd, "animate"))
		{
			float strength = atof(Cmd_Argv(1));
			int i;
			if (!sko->doll)
			{
				skel_copy_toabs(sko, psko?psko:sko, 0, sko->numbones);
				if (!doll || !rag_instanciate(sko, doll, emat, wed, scale))
				{
					Con_Printf("animate: doll not instanciated yet\n");
					return;
				}
			}
			sko->numanimated = 0;

			for (i = 0; i < sko->numbodies; i++)
			{
				sko->body[i].animstrength = sko->doll->body[i].animate * strength;
				if (sko->body[i].animstrength)
					sko->numanimated++;
			}

			if (sko->numanimated)
			{
				//make sure the animation target is valid.
				skel_copy_toabs(sko, psko?psko:sko, 0, sko->numbones);
				rag_animate(sko, sko->doll, emat);
			}
			G_FLOAT(OFS_RETURN) = 1;
			return;
		}
		else if (!stricmp(cmd, "doll"))
			doll = sko->model?rag_loaddoll(sko->model, Cmd_Argv(1), sko->numbones):NULL;
		else if (!stricmp(cmd, "dollstring"))
			doll = sko->model?rag_createdollfromstring(sko->model, "", sko->numbones, ragname):NULL;
		else if (!stricmp(cmd, "dollsource"))	//FTESurf Patch 2309: the model's .phy ragdoll; returns 0 when it has none
		{
			doll = sko->model?rag_loadsourcedoll(sko->model, sko->numbones):NULL;
			if (!doll)
				return;
		}
		else if (!stricmp(cmd, "cleardoll"))
			doll = NULL;
		else
		{
			Con_Printf("PF_skel_ragedit: Unsupported command.\n");
			return;
		}
	}

	if (sko->doll != doll)
	{
		rag_uninstanciate(sko);
		if (!doll)
		{
			G_FLOAT(OFS_RETURN) = 1;	//technically success.
			return;
		}
		skel_copy_toabs(sko, psko?psko:sko, 0, sko->numbones);
		if (!rag_instanciate(sko, doll, emat, wed, scale))
		{
			rag_uninstanciate(sko);
			Con_DPrintf("PF_skel_ragedit: unable to instanciate objects\n");
			G_FLOAT(OFS_RETURN) = 0;
			return;
		}
		if (sko->numanimated)
			rag_animate(sko, doll, emat);
#if defined(HAVE_CLIENT) && defined(CSQC_DAT)
		if (interpolate)
		{
			extern world_t csqc_world;
			sko->interpolate = sko->world == &csqc_world;
#ifdef STATIC_BOX3D
			sko->water = water;
#endif
		}
#else
		(void)interpolate;
#endif
	}
	else if (!doll)
	{
		G_FLOAT(OFS_RETURN) = !!*ragname;	//technically success.
		return;
	}
	else if (sko->numanimated)
	{
		skel_copy_toabs(sko, psko?psko:sko, 0, sko->numbones);
		rag_animate(sko, doll, emat);
	}

	if (psko == sko)
	{
		Con_Printf("PF_skel_ragedit: cannot use the same skeleton for animation source\n");
		G_FLOAT(OFS_RETURN) = 0;
		return;
	}
	G_FLOAT(OFS_RETURN) = rag_derive(sko, psko, emat);
#endif
}

void QCBUILTIN PF_skel_ragedit(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	skel_ragedit(prinst, pr_globals, false);
}

#ifdef RAGDOLL
// Like skel_ragupdate, with opt-in uniform entity scale when creating a doll.
void QCBUILTIN PF_skel_ragedit_scaled(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	skel_ragedit(prinst, pr_globals, true);
}
#endif

//float(float modelindex) skel_create (FTE_CSQC_SKELETONOBJECTS)
void QCBUILTIN PF_skel_create (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;

	int numbones;
	skelobject_t *skelobj;
	model_t *model;
	int midx;
	int type;

	midx = G_FLOAT(OFS_PARM0);
	type = (prinst->callargc > 1)?G_FLOAT(OFS_PARM1):SKEL_RELATIVE;

	//default to failure
	G_FLOAT(OFS_RETURN) = 0;

	model = w->Get_CModel(w, midx);
	if (!model)
		return; //no model set, can't get a skeleton

	numbones = Mod_GetNumBones(model, type != SKEL_RELATIVE);
	if (!numbones)
	{
//		isabs = true;
//		numbones = Mod_GetNumBones(model, isabs);
//		if (!numbones)
			return;	//this isn't a skeletal model.
	}

	skelobj = skel_create(w, numbones);
	if (!skelobj)
		return;	//couldn't get one, ran out of memory or something?

	skelobj->modelindex = midx;
	skelobj->model = model;
	skelobj->type = type;

	/*
	for (i = 0; i < numbones; i++)
	{
		galiasbone_t *bones = Mod_GetBoneInfo(skelobj->model);
		Matrix3x4_Invert_Simple(bones[i].inverse, skelobj->bonematrix + i*12);
	}
	skelobj->type = SKOT_ABSOLUTE;
	*/

	G_FLOAT(OFS_RETURN) = (skelobj - skelobjects) + 1;
}

//float(float skel, entity ent, float modelindex, float retainfrac, float firstbone, float lastbone) skel_build (FTE_CSQC_SKELETONOBJECTS)
void QCBUILTIN PF_skel_build(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int skelidx = G_FLOAT(OFS_PARM0);
	wedict_t *ent = (wedict_t*)G_EDICT(prinst, OFS_PARM1);
	int midx = G_FLOAT(OFS_PARM2);
	float retainfrac = G_FLOAT(OFS_PARM3);
	int firstbone = G_FLOAT(OFS_PARM4)-1;
	int lastbone = G_FLOAT(OFS_PARM5)-1;
	float addition = (prinst->callargc>6)?G_FLOAT(OFS_PARM6):1-retainfrac;

	int i, j;
	int numbones;
	framestate_t fstate;
	skelobject_t *skelobj;
	model_t *model;
	galiasbone_t *boneinfo;

	//default to failure
	G_FLOAT(OFS_RETURN) = 0;

	model = w->Get_CModel(w, midx);
	if (!model)
		return; //invalid model, can't get a skeleton

	//nettest fix: fstate is an uninitialised stack local, and cs_getframestate only fills
	//frame-blend slots [0] and [1] (the 4-slot path is #if 0'd out).  Without this memset,
	//slots [2]/[3] keep stack GARBAGE, so Alias_BuildSkelLerps blends in two phantom poses
	//with huge weights -> the whole skeleton's bone translations scale up (the "stretched
	//limbs" player-model warp).  Zero it so only the real [0]/[1] influences are used.
	memset(&fstate, 0, sizeof(fstate));
	w->Get_FrameState(w, ent, &fstate);

	//heh... don't copy.
	fstate.bonecount = 0;
	fstate.bonestate = NULL;

	if (!skelidx)
	{
		numbones = Mod_GetNumBones(model, false);
		if (!numbones)
		{
			return;	//this isn't a skeletal model.
		}
		skelobj = skel_create(w, numbones);
	}
	else
		skelobj = skel_get(w, skelidx);
	if (!skelobj)
		return;	//couldn't get one, ran out of memory or something?

	if (skelobj->model)
		boneinfo = Mod_GetBoneInfo(skelobj->model, &numbones);
	else
		boneinfo = NULL;
	numbones = skelobj->numbones;


	if (lastbone < 0)
		lastbone = numbones;
	if (lastbone > numbones)
		lastbone = numbones;
	if (firstbone < 0)
		firstbone = 0;
	if (lastbone < firstbone)
		lastbone = firstbone;

	if (skelobj->type != SKEL_RELATIVE)
	{
		if (firstbone > 0 || lastbone < skelobj->numbones || retainfrac)
		{
			Con_Printf("skel_build on non-relative skeleton\n");
			return;
		}
		skelobj->type = SKEL_RELATIVE;	//entire model will get replaced, convert it.
	}

	if (retainfrac == 0)
	{
		if (addition == 0) /*wipe it*/
			memset(skelobj->bonematrix + firstbone*12, 0, sizeof(float)*12*(lastbone-firstbone));
		else if (addition == 1) /*replace everything*/
		{
			if (Mod_GetBoneRelations(model, firstbone, lastbone, boneinfo, &fstate, skelobj->bonematrix) != lastbone)
				return;
		}
		else
		{
			//scale new
			float relationsbuf[MAX_BONES*12];
			Mod_GetBoneRelations(model, firstbone, lastbone, boneinfo, &fstate, relationsbuf);
			for (i = firstbone; i < lastbone; i++)
			{
				for (j = 0; j < 12; j++)
					skelobj->bonematrix[i*12+j] = addition*relationsbuf[i*12+j];
			}
		}
	}
	else
	{
		float relationsbuf[MAX_BONES*12];

		if (retainfrac != 1)
		{
			//rescale the existing bones
			for (i = firstbone; i < lastbone; i++)
			{
				for (j = 0; j < 12; j++)
					skelobj->bonematrix[i*12+j] *= retainfrac;
			}
		}

		//just add
		Mod_GetBoneRelations(model, firstbone, lastbone, boneinfo, &fstate, relationsbuf);
		if (addition == 1)
		{
			for (i = firstbone; i < lastbone; i++)
			{
				for (j = 0; j < 12; j++)
					skelobj->bonematrix[i*12+j] += relationsbuf[i*12+j];
			}
		}
		else
		{
			for (i = firstbone; i < lastbone; i++)
			{
				for (j = 0; j < 12; j++)
					skelobj->bonematrix[i*12+j] += addition*relationsbuf[i*12+j];
			}
		}
	}

	//nettest warp fix (Patch 43): skel_build fills the QC skeleton via Mod_GetBoneRelations,
	//a DIFFERENT blend path than the render's Alias_BlendBoneData, so the same un-renormalized
	//frame-blend scale lands here and compounds down the relative chain (head/root -> inf, +
	//feeds the gun mirror).  Clean every (re)built bone so render + gettaginfo + skel_get_* see a
	//proper rotation.  Same gate as the render patch (r_skel_blendnormalize, relative only).
	if (skelobj->type == SKEL_RELATIVE && r_skel_blendnormalize.ival)
	{
		for (i = firstbone; i < lastbone; i++)
			Alias_RenormalizeBoneMatrix(skelobj->bonematrix + i*12);
	}

	G_FLOAT(OFS_RETURN) = (skelobj - skelobjects) + 1;
}

typedef struct
{
	int sourcemodelindex;
	int sourceskel;
	int firstbone;
	int lastbone;
	float prescale;	//0 destroys existing data, 1 retains it.
	float scale[4];
	int animation[4];
	float animationtime[4];

	//halflife models
	float subblend[2];
	float controllers[5];
} skelblend_t;
//float(float skel, int numblends, skelblend_t *blenddata, int structsize) skel_build_ptr
void QCBUILTIN PF_skel_build_ptr(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int skelidx = G_FLOAT(OFS_PARM0);
	int numblends = G_INT(OFS_PARM1);
	int blends_qcptr = G_INT(OFS_PARM2);
	int structsize = G_INT(OFS_PARM3);

	skelblend_t *fte_restrict blends = (skelblend_t*)(prinst->stringtable+blends_qcptr);
	int i, j;
	framestate_t fstate;
	skelobject_t *skelobj;

	float relationsbuf[MAX_BONES*12];
	float scale;
	int numbones, firstbone, lastbone;
	model_t *model;
	qboolean noadd;
	const galiasbone_t *boneinfo = NULL;

	//default to failure
	G_FLOAT(OFS_RETURN) = 0;

	memset(&fstate, 0, sizeof(fstate));

	skelobj = skel_get(w, skelidx);
	if (!skelobj)
		return;	//couldn't get one, ran out of memory or something?

	if (structsize < sizeof(skelblend_t))
		return;	//enforce a minimum size...

	for(; numblends --> 0; blends = (skelblend_t*)((char*)blends + structsize))
	{
		noadd = blends->scale[0] == 0 && blends->scale[1] == 0 && blends->scale[2] == 0 && blends->scale[3] == 0;
		if (blends->prescale == 1 && noadd)
			continue;	//does nothing to the model, skip it before wasting too much time.
			
		if (blends->sourceskel)
		{
			skelobject_t *srcskel = skel_get(w, blends->sourceskel);
			if (!srcskel)
				continue;
			model = srcskel->model;
			if (!model)
				continue; //invalid model, can't get a skeleton
			fstate.bonecount = numbones = srcskel->numbones;
			fstate.bonestate = srcskel->bonematrix;
			fstate.skeltype = srcskel->type;
		}
		else
		{
			fstate.bonecount = 0;
			fstate.bonestate = NULL;
			fstate.skeltype = SKEL_RELATIVE;

			if (blends->sourcemodelindex)
				model = w->Get_CModel(w, blends->sourcemodelindex);
			else
				model = w->Get_CModel(w, skelobj->modelindex);
			if (!model)
				continue; //invalid model, can't get a skeleton

			numbones = Mod_GetNumBones(model, false);
			if (!numbones)
				continue;	//this isn't a skeletal model.
		}

		firstbone = blends->firstbone-1;
		lastbone = blends->lastbone-1;

		if (lastbone < 0)
			lastbone = numbones;
		if (lastbone > numbones)
			lastbone = numbones;
		if (firstbone < 0)
			firstbone = 0;
		if (lastbone < firstbone)
			lastbone = firstbone;

		fstate.g[FS_REG].endbone = 0x7fffffff;
		for (i = 0; i < FRAME_BLENDS; i++)
		{
			fstate.g[FS_REG].frame[i] = blends->animation[i];
			fstate.g[FS_REG].frametime[i] = blends->animationtime[i];
			fstate.g[FS_REG].lerpweight[i] = blends->scale[i];
		}
#ifdef HALFLIFEMODELS
		fstate.g[FS_REG].subblendfrac = blends->subblend[0];
		fstate.g[FS_REG].subblend2frac = blends->subblend[1];
		fstate.bonecontrols[0] = blends->controllers[0];
		fstate.bonecontrols[1] = blends->controllers[1];
		fstate.bonecontrols[2] = blends->controllers[2];
		fstate.bonecontrols[3] = blends->controllers[3];
		fstate.bonecontrols[4] = blends->controllers[4];
#endif

		if (skelobj->type != SKEL_RELATIVE)
		{
			if (firstbone > 0 || lastbone < skelobj->numbones || blends->prescale)
			{
				Con_Printf("skel_build on non-relative skeleton\n");
				return;
			}
			skelobj->type = SKEL_RELATIVE;	//entire model will get replaced, convert it.
		}
		if (noadd)
		{
			if (blends->prescale == 0)
				memset(skelobj->bonematrix+firstbone*12, 0, sizeof(float)*12);
			else
			{	//just rescale the existing bones
				scale = blends->prescale;
				for (i = firstbone; i < lastbone; i++)
				{
					for (j = 0; j < 12; j++)
						skelobj->bonematrix[i*12+j] *= scale;
				}
			}
		}
		else if (blends->prescale == 0) //new data only. directly replace the existing data
			Mod_GetBoneRelations(model, firstbone, lastbone, boneinfo, &fstate, skelobj->bonematrix);
		else
		{
			if (blends->prescale != 1)
			{	//rescale the existing bones
				scale = blends->prescale;
				for (i = firstbone; i < lastbone; i++)
				{
					for (j = 0; j < 12; j++)
						skelobj->bonematrix[i*12+j] *= scale;
				}
			}

			Mod_GetBoneRelations(model, firstbone, lastbone, boneinfo, &fstate, relationsbuf);
			for (i = firstbone; i < lastbone; i++)
			{
				for (j = 0; j < 12; j++)
					skelobj->bonematrix[i*12+j] += relationsbuf[i*12+j];
			}
		}
	}

	G_FLOAT(OFS_RETURN) = (skelobj - skelobjects) + 1;
}

//float(float skel) skel_get_numbones (FTE_CSQC_SKELETONOBJECTS)
void QCBUILTIN PF_skel_get_numbones (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int skelidx = G_FLOAT(OFS_PARM0);
	skelobject_t *skelobj;

	skelobj = skel_get(w, skelidx);

	if (!skelobj)
		G_FLOAT(OFS_RETURN) = 0;
	else
		G_FLOAT(OFS_RETURN) = skelobj->numbones;
}

//string(float skel, float bonenum) skel_get_bonename (FTE_CSQC_SKELETONOBJECTS) (returns tempstring)
void QCBUILTIN PF_skel_get_bonename (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int skelidx = G_FLOAT(OFS_PARM0);
	int boneidx = G_FLOAT(OFS_PARM1);
	skelobject_t *skelobj;

	skelobj = skel_get(w, skelidx);

	if (!skelobj)
		G_INT(OFS_RETURN) = 0;
	else
	{
		RETURN_TSTRING(Mod_GetBoneName(skelobj->model, boneidx));
	}
}

//float(float skel, float bonenum) skel_get_boneparent (FTE_CSQC_SKELETONOBJECTS)
void QCBUILTIN PF_skel_get_boneparent (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int skelidx = G_FLOAT(OFS_PARM0);
	int boneidx = G_FLOAT(OFS_PARM1);
	skelobject_t *skelobj;

	skelobj = skel_get(w, skelidx);

	if (!skelobj)
		G_FLOAT(OFS_RETURN) = 0;
	else
		G_FLOAT(OFS_RETURN) = Mod_GetBoneParent(skelobj->model, boneidx);
}

//float(float skel, string tagname) skel_find_bone (FTE_CSQC_SKELETONOBJECTS)
void QCBUILTIN PF_skel_find_bone (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int skelidx = G_FLOAT(OFS_PARM0);
	const char *bname = PR_GetStringOfs(prinst, OFS_PARM1);
	skelobject_t *skelobj;

	skelobj = skel_get(w, skelidx);
	if (!skelobj)
		G_FLOAT(OFS_RETURN) = 0;
	else
		G_FLOAT(OFS_RETURN) = Mod_TagNumForName(skelobj->model, bname, 0);
}

//vector(float skel, float bonenum) skel_get_bonerel (FTE_CSQC_SKELETONOBJECTS) (sets v_forward etc)
void QCBUILTIN PF_skel_get_bonerel (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int skelidx = G_FLOAT(OFS_PARM0);
	int boneidx = G_FLOAT(OFS_PARM1)-1;
	skelobject_t *skelobj = skel_get(w, skelidx);
	if (!skelobj || (unsigned int)boneidx >= skelobj->numbones)
		bonematident_toqcvectors(w->g.v_forward, w->g.v_right, w->g.v_up, G_VECTOR(OFS_RETURN));
	else if (skelobj->type!=SKEL_RELATIVE)
	{
		float tmp[12];
		float invparent[12];
		int parent;
		/*invert the parent, multiply that against the child, we now know the transform required to go from parent to child. woo.*/
		parent = Mod_GetBoneParent(skelobj->model, boneidx+1)-1;
		Matrix3x4_Invert(skelobj->bonematrix+12*parent, invparent);
		Matrix3x4_Multiply(invparent, skelobj->bonematrix+12*boneidx, tmp);
		bonemat_toqcvectors(tmp, w->g.v_forward, w->g.v_right, w->g.v_up, G_VECTOR(OFS_RETURN));
	}
	else
		bonemat_toqcvectors(skelobj->bonematrix+12*boneidx, w->g.v_forward, w->g.v_right, w->g.v_up, G_VECTOR(OFS_RETURN));
}

//vector(float skel, float bonenum) skel_get_boneabs (FTE_CSQC_SKELETONOBJECTS) (sets v_forward etc)
void QCBUILTIN PF_skel_get_boneabs (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int skelidx = G_FLOAT(OFS_PARM0);
	int boneidx = G_FLOAT(OFS_PARM1)-1;
	float workingm[12], tempmatrix[3][4];
	int i;
	skelobject_t *skelobj = skel_get(w, skelidx);

	if (!skelobj || (unsigned int)boneidx >= skelobj->numbones)
		bonematident_toqcvectors(w->g.v_forward, w->g.v_right, w->g.v_up, G_VECTOR(OFS_RETURN));
	else if (skelobj->type != SKEL_RELATIVE)
	{
		//can just copy it out
		bonemat_toqcvectors(skelobj->bonematrix + boneidx*12, w->g.v_forward, w->g.v_right, w->g.v_up, G_VECTOR(OFS_RETURN));
	}
	else
	{
		//we need to work out the abs position

		//testme

		//set up an identity matrix
		for (i = 0;i < 12;i++)
			workingm[i] = 0;
		workingm[0] = 1;
		workingm[5] = 1;
		workingm[10] = 1;

		while(boneidx >= 0)
		{
			//copy out the previous working matrix, so we don't stomp on it
			memcpy(tempmatrix, workingm, sizeof(tempmatrix));
			R_ConcatTransforms((void*)(skelobj->bonematrix + boneidx*12), (void*)tempmatrix, (void*)workingm);

			boneidx = Mod_GetBoneParent(skelobj->model, boneidx+1)-1;
		}
		bonemat_toqcvectors(workingm, w->g.v_forward, w->g.v_right, w->g.v_up, G_VECTOR(OFS_RETURN));
	}
}

//void(entity ent, float bonenum, vector org, optional fwd, right, up) skel_set_bone_world (FTE_CSQC_SKELETONOBJECTS2) (reads v_forward etc)
void QCBUILTIN PF_skel_set_bone_world (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	wedict_t *ent = G_WEDICT(prinst, OFS_PARM0);
	unsigned int boneidx = G_FLOAT(OFS_PARM1)-1;
	pvec_t *matrix[3];
	skelobject_t *skelobj;
	float *bone;
	float childworld[12], parentinv[12];

	/*sort out the parameters*/
	if (prinst->callargc == 4)
	{
		pvec3_t d[3], a;
		a[0] = G_VECTOR(OFS_PARM3)[0] * r_meshpitch.value; /*mod_alias bug*/
		a[1] = G_VECTOR(OFS_PARM3)[1];
		a[2] = G_VECTOR(OFS_PARM3)[2];
		AngleVectors(a, d[0], d[1], d[2]);
		bonemat_fromqcvectors(childworld, d[0], d[1], d[2], G_VECTOR(OFS_PARM2));
	}
	else
	{
		if (prinst->callargc > 5)
		{
			matrix[0] = G_VECTOR(OFS_PARM3);
			matrix[1] = G_VECTOR(OFS_PARM4);
			matrix[2] = G_VECTOR(OFS_PARM5);
		}
		else
		{
			matrix[0] = w->g.v_forward;
			matrix[1] = w->g.v_right;
			matrix[2] = w->g.v_up;
		}
		bonemat_fromqcvectors(childworld, matrix[0], matrix[1], matrix[2], G_VECTOR(OFS_PARM2));
	}

	/*make sure the skeletal object is correct*/
	skelobj = skel_get(w, ent->xv->skeletonindex);
	if (!skelobj || boneidx >= skelobj->numbones)
		return;

	/*get the inverse of the parent matrix*/
	{
		float parentabs[12];
		float parentw[12];
		float parentent[12];
		framestate_t fstate;
		w->Get_FrameState(w, ent, &fstate);
		if (skelobj->type == SKEL_ABSOLUTE || !Mod_GetTag(skelobj->model, Mod_GetBoneParent(skelobj->model, boneidx+1), &fstate, parentabs))
		{
			bonemat_fromentity(w, ent, parentw);
		}
		else
		{
			bonemat_fromentity(w, ent, parentent);
			Matrix3x4_Multiply(parentabs, parentent, parentw);
		}
		Matrix3x4_Invert(parentw, parentinv);
	}

	/*calc the result*/
	bone = skelobj->bonematrix+12*boneidx;
	Matrix3x4_Multiply(childworld, parentinv, bone);

	//nettest warp fix (Patch 46): the multiply above stores the parent-relative bone VERBATIM.
	//A non-unit childworld (gettaginfo chain-walks the deformed spine and compounds residual
	//frame-blend scale) or a non-unit parentinv lands here and, on a relative skeleton, compounds
	//down the chain + feeds the gun mirror.  Renormalize the write — the CSQC parallel of Patch 43's
	//skel_build renorm — so the QC no longer needs to scrub bones after every skel_set_bone_world.
	if (skelobj->type == SKEL_RELATIVE && r_skel_blendnormalize.ival)
		Alias_RenormalizeBoneMatrix(bone);
}

//void(float skel, float bonenum, vector org) skel_set_bone (FTE_CSQC_SKELETONOBJECTS) (reads v_forward etc)
void QCBUILTIN PF_skel_set_bone (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int skelidx = G_FLOAT(OFS_PARM0);
	unsigned int boneidx = G_FLOAT(OFS_PARM1)-1;
	float *matrix[3];
	skelobject_t *skelobj;
	float *bone;

	if (prinst->callargc > 5)
	{
		matrix[0] = G_VECTOR(OFS_PARM3);
		matrix[1] = G_VECTOR(OFS_PARM4);
		matrix[2] = G_VECTOR(OFS_PARM5);
	}
	else
	{
		matrix[0] = w->g.v_forward;
		matrix[1] = w->g.v_right;
		matrix[2] = w->g.v_up;
	}

	skelobj = skel_get(w, skelidx);
	if (!skelobj || boneidx >= skelobj->numbones)
		return;

	bone = skelobj->bonematrix+12*boneidx;
	bonemat_fromqcvectors(bone, matrix[0], matrix[1], matrix[2], G_VECTOR(OFS_PARM2));
}

//void(float skel, float bonenum, vector org [, vector fwd, vector right, vector up]) skel_mul_bone (FTE_CSQC_SKELETONOBJECTS) (reads v_forward etc)
void QCBUILTIN PF_skel_premul_bone (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int skelidx = G_FLOAT(OFS_PARM0);
	int boneidx = G_FLOAT(OFS_PARM1)-1;
	float temp[3][4];
	float mult[3][4];
	skelobject_t *skelobj;
	if (prinst->callargc > 5)
		bonemat_fromqcvectors((float*)mult, G_VECTOR(OFS_PARM3), G_VECTOR(OFS_PARM4), G_VECTOR(OFS_PARM5), G_VECTOR(OFS_PARM2));
	else
		bonemat_fromqcvectors((float*)mult, w->g.v_forward, w->g.v_right, w->g.v_up, G_VECTOR(OFS_PARM2));

	skelobj = skel_get(w, skelidx);
	if (!skelobj || boneidx >= skelobj->numbones)
		return;

	//this is backwards. it rotates the EXISTING position around the passed position. this makes it hard to work with bones that have existing animation data (even if its a static transform).
	Vector4Copy(skelobj->bonematrix+12*boneidx+0, temp[0]);
	Vector4Copy(skelobj->bonematrix+12*boneidx+4, temp[1]);
	Vector4Copy(skelobj->bonematrix+12*boneidx+8, temp[2]);
	R_ConcatTransforms((void*)mult, (void*)temp, (float(*)[4])(skelobj->bonematrix+12*boneidx));
}
void QCBUILTIN PF_skel_postmul_bone (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int skelidx = G_FLOAT(OFS_PARM0);
	int boneidx = G_FLOAT(OFS_PARM1)-1;
	float temp[3][4];
	float mult[3][4];
	skelobject_t *skelobj;
	if (prinst->callargc > 5)
		bonemat_fromqcvectors((float*)mult, G_VECTOR(OFS_PARM3), G_VECTOR(OFS_PARM4), G_VECTOR(OFS_PARM5), G_VECTOR(OFS_PARM2));
	else
		bonemat_fromqcvectors((float*)mult, w->g.v_forward, w->g.v_right, w->g.v_up, G_VECTOR(OFS_PARM2));

	skelobj = skel_get(w, skelidx);
	if (!skelobj || boneidx >= skelobj->numbones)
		return;

	Vector4Copy(skelobj->bonematrix+12*boneidx+0, temp[0]);
	Vector4Copy(skelobj->bonematrix+12*boneidx+4, temp[1]);
	Vector4Copy(skelobj->bonematrix+12*boneidx+8, temp[2]);
	R_ConcatTransforms((void*)temp, (void*)mult, (float(*)[4])(skelobj->bonematrix+12*boneidx));
}

//void(float skel, float startbone, float endbone, vector org) skel_mul_bone (FTE_CSQC_SKELETONOBJECTS) (reads v_forward etc)
void QCBUILTIN PF_skel_premul_bones (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int skelidx = G_FLOAT(OFS_PARM0);
	unsigned int startbone = G_FLOAT(OFS_PARM1)-1;
	unsigned int endbone = G_FLOAT(OFS_PARM2)-1;
	float temp[3][4];
	float mult[3][4];
	skelobject_t *skelobj;
	if (prinst->callargc > 6)
		bonemat_fromqcvectors((float*)mult, G_VECTOR(OFS_PARM4), G_VECTOR(OFS_PARM5), G_VECTOR(OFS_PARM6), G_VECTOR(OFS_PARM3));
	else
		bonemat_fromqcvectors((float*)mult, w->g.v_forward, w->g.v_right, w->g.v_up, G_VECTOR(OFS_PARM3));

	skelobj = skel_get(w, skelidx);
	if (!skelobj)
		return;

	if (startbone == -1)
		startbone = 0;
	if (endbone == -1)
		endbone = skelobj->numbones;
	else if (endbone > skelobj->numbones)
		endbone = skelobj->numbones;

	while(startbone < endbone)
	{
		Vector4Copy(skelobj->bonematrix+12*startbone+0, temp[0]);
		Vector4Copy(skelobj->bonematrix+12*startbone+4, temp[1]);
		Vector4Copy(skelobj->bonematrix+12*startbone+8, temp[2]);
		R_ConcatTransforms((void*)mult, (void*)temp, (float(*)[4])(skelobj->bonematrix+12*startbone));

		startbone++;
	}
}

//void(float skeldst, float skelsrc, float startbone, float entbone) skel_copybones (FTE_CSQC_SKELETONOBJECTS)
void QCBUILTIN PF_skel_copybones (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int skeldst = G_FLOAT(OFS_PARM0);
	int skelsrc = G_FLOAT(OFS_PARM1);
	int startbone = G_FLOAT(OFS_PARM2)-1;
	int endbone = G_FLOAT(OFS_PARM3)-1;

	skelobject_t *skelobjdst;
	skelobject_t *skelobjsrc;

	skelobjdst = skel_get(w, skeldst);
	skelobjsrc = skel_get(w, skelsrc);
	if (!skelobjdst || !skelobjsrc)
		return;
	if (startbone == -1)
		startbone = 0;
	if (endbone == -1)
		endbone = skelobjdst->numbones;
	if (endbone > skelobjdst->numbones)
		endbone = skelobjdst->numbones;
	if (endbone > skelobjsrc->numbones)
		endbone = skelobjsrc->numbones;

	if (skelobjsrc->type == skelobjdst->type)
	{
		while(startbone < endbone)
		{
			Vector4Copy(skelobjsrc->bonematrix+12*startbone+0, skelobjdst->bonematrix+12*startbone+0);
			Vector4Copy(skelobjsrc->bonematrix+12*startbone+4, skelobjdst->bonematrix+12*startbone+4);
			Vector4Copy(skelobjsrc->bonematrix+12*startbone+8, skelobjdst->bonematrix+12*startbone+8);

			startbone++;
		}
	}
	else if (skelobjsrc->type == SKEL_RELATIVE && skelobjdst->type == SKEL_ABSOLUTE)
	{
		/*copy from relative to absolute*/
		skel_copy_toabs(skelobjdst, skelobjsrc, startbone, endbone);
	}
	else
	{
		/*copy from absolute to relative*/
		//FIXME
	}
}

//void(float skel) skel_delete (FTE_CSQC_SKELETONOBJECTS)
void QCBUILTIN PF_skel_delete (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int skelidx = G_FLOAT(OFS_PARM0);
	skelobject_t *skelobj;

	skelobj = skel_get(w, skelidx);
	if (skelobj)
	{
		skelobj->inuse = 2;	//2 means don't reuse yet.
		skelobj->modelindex = 0;
		skelobj->model = NULL;
		pendingkill = true;
	}
}

//vector(entity ent, float tag) gettaginfo (DP_MD3_TAGSINFO)
void QCBUILTIN PF_gettaginfo (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	wedict_t *ent = G_WEDICT(prinst, OFS_PARM0);
	int tagnum = G_FLOAT(OFS_PARM1);
	int tagent = ent->xv->tag_entity;
	int chain = 10;

	float transent[12];
	float transforms[12];
	float result[12];
	float result2[12];

	framestate_t fstate;

	w->Get_FrameState(w, ent, &fstate);
	if (!Mod_GetTag(w->Get_CModel(w, ent->v->modelindex), tagnum, &fstate, transforms))
		bonemat_fromidentity(transforms);

	bonemat_fromentity(w, ent, transent);
	R_ConcatTransforms((void*)transent, (void*)transforms, (void*)result);

	while (tagent && chain --> 0)
	{
		ent = PROG_TO_WEDICT(prinst, tagent);
		w->Get_FrameState(w, ent, &fstate);
		if (!Mod_GetTag(w->Get_CModel(w, ent->v->modelindex), tagnum, &fstate, transforms))
			bonemat_fromidentity(transforms);

		bonemat_fromentity(w, ent, transent);
		R_ConcatTransforms((void*)transforms, (void*)result, (void*)result2);
		R_ConcatTransforms((void*)transent, (void*)result2, (void*)result);

		tagent = ent->xv->tag_entity;
		tagnum = ent->xv->tag_index;
	}

	bonemat_toqcvectors(result, w->g.v_forward, w->g.v_right, w->g.v_up, G_VECTOR(OFS_RETURN));

/*	//extra info for dp compat.
	gettaginfo_parent = parentofbone(tagnum);
	gettaginfo_name = nameofbone(tagnum);
	bonemat_toqcvectors(relbonetransform(fstate, tagnum), gettaginfo_forward, gettaginfo_right, gettaginfo_up, gettaginfo_offset);
*/
}

//writes to axis+origin. returns root entity.
wedict_t *skel_gettaginfo_args (pubprogfuncs_t *prinst, vec3_t axis[3], vec3_t origin, int tagent, int tagnum)
{
	world_t *w = prinst->parms->user;
	wedict_t *ent = NULL;
	int chain = 10;

	float transent[12];
	float transforms[12];
	float result[12];
	float result2[12];
	framestate_t fstate;

	bonemat_fromaxisorg(result, axis, origin);

	while (tagent && chain --> 0)
	{
		ent = PROG_TO_WEDICT(prinst, tagent);
		w->Get_FrameState(w, ent, &fstate);
		if (!Mod_GetTag(w->Get_CModel(w, ent->v->modelindex), tagnum, &fstate, transforms))
			bonemat_fromidentity(transforms);

		bonemat_fromentity(w, ent, transent);
		R_ConcatTransforms((void*)transforms, (void*)result, (void*)result2);
		R_ConcatTransforms((void*)transent, (void*)result2, (void*)result);

		tagent = ent->xv->tag_entity;
		tagnum = ent->xv->tag_index;
	}

	bonemat_toaxisorg(result, axis, origin);
	return ent;
}

//vector(entity ent, string tagname) gettagindex (DP_MD3_TAGSINFO)
void QCBUILTIN PF_gettagindex (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	wedict_t *ent = G_WEDICT(prinst, OFS_PARM0);
	const char *tagname = PR_GetStringOfs(prinst, OFS_PARM1);
	model_t *mod = *tagname?w->Get_CModel(w, ent->v->modelindex):NULL;
	if (mod)
		G_FLOAT(OFS_RETURN) = Mod_TagNumForName(mod, tagname, 0);
	else
		G_FLOAT(OFS_RETURN) = 0;
}

//string(float modidx, float framenum) frametoname
void QCBUILTIN PF_frametoname (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int modelindex = G_FLOAT(OFS_PARM0);
	unsigned int animnum = G_FLOAT(OFS_PARM1);
	int surfaceidx = 0;
	model_t *mod = w->Get_CModel(w, modelindex);
	const char *n = Mod_FrameNameForNum(mod, surfaceidx, animnum);

	if (n)
		RETURN_TSTRING(n);
	else
		G_INT(OFS_RETURN) = 0;	//null string (which is also empty in qc)
}

void QCBUILTIN PF_frameforname (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int modelindex = G_FLOAT(OFS_PARM0);
	int surfaceidx = 0;
	const char *str = PF_VarString(prinst, 1, pr_globals);
	model_t *mod = w->Get_CModel(w, modelindex);

	if (mod)
		G_FLOAT(OFS_RETURN) = Mod_FrameNumForName(mod, surfaceidx, str);
	else
		G_FLOAT(OFS_RETURN) = -1;
}
void QCBUILTIN PF_frameforaction (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int modelindex = G_FLOAT(OFS_PARM0);
	int surfaceidx = 0;
	int actionid = G_INT(OFS_PARM1);
	model_t *mod = w->Get_CModel(w, modelindex);

	if (mod)
		G_FLOAT(OFS_RETURN) = Mod_FrameNumForAction(mod, surfaceidx, actionid);
	else
		G_FLOAT(OFS_RETURN) = -1;
}
void QCBUILTIN PF_frameduration (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int modelindex = G_FLOAT(OFS_PARM0);
	unsigned int framenum = G_FLOAT(OFS_PARM1);
	int surfaceidx = 0;
	model_t *mod = w->Get_CModel(w, modelindex);

	if (mod)
		G_FLOAT(OFS_RETURN) = Mod_GetFrameDuration(mod, surfaceidx, framenum);
	else
		G_FLOAT(OFS_RETURN) = 0;
}
void QCBUILTIN PF_modelframecount (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	unsigned int modelindex = G_FLOAT(OFS_PARM0);
	model_t *mod = w->Get_CModel(w, modelindex);

	if (mod)
		G_FLOAT(OFS_RETURN) = Mod_GetFrameCount(mod);
	else
		G_FLOAT(OFS_RETURN) = 0;
}

//float(float modelindex, string bonename, float hitgroup, vector mins, vector maxs) addmodelhitbox
//nettest Patch 36 Part B: register a per-bone hitbox on an alias/IQM model so that
//MOVE_HITMODEL traces the box (reporting its hitgroup via trace_surface_id) rather than
//the mesh triangles. Returns 1 if the bone exists and the box was stored, else 0.
void QCBUILTIN PF_addmodelhitbox (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	unsigned int modelindex = G_FLOAT(OFS_PARM0);
	const char *bonename = PR_GetStringOfs(prinst, OFS_PARM1);
	int hitgroup = G_FLOAT(OFS_PARM2);
	float *bmins = G_VECTOR(OFS_PARM3);
	float *bmaxs = G_VECTOR(OFS_PARM4);
	model_t *mod = w->Get_CModel(w, modelindex);

	G_FLOAT(OFS_RETURN) = Mod_AddHitbox(mod, bonename, hitgroup, bmins, bmaxs) ? 1 : 0;
}

//void(float modidx, float framenum, __inout float basetime, float targettime, void(float timestamp, int code, string data) callback)
void QCBUILTIN PF_processmodelevents (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	int modelindex = G_FLOAT(OFS_PARM0);
	unsigned int frame = G_FLOAT(OFS_PARM1);
	float basetime = G_FLOAT(OFS_PARM2);
	float targettime = G_FLOAT(OFS_PARM3);
	func_t callback = G_INT(OFS_PARM4);
	model_t *mod = w->Get_CModel(w, modelindex);
	float starttime, timestamp;

	if (targettime == basetime)
		return;	//don't refire the same event multiple times.

	//returns all basetime <= eventtime < targettime

	if (mod)
	{
		if (mod->type == mod_alias)
		{	//slightly more optimised path that is kinda redundant, but w/e
			galiasinfo_t *ga = Mod_Extradata(mod);
			galiasanimation_t *anim = ga->ofsanimations + frame;
			galiasevent_t *ev;
			float loopduration;
			if (frame < (unsigned int)ga->numanimations && anim->events)
			{
				if (anim->loop)
				{
					loopduration = anim->rate * anim->numposes;
					starttime = loopduration*(unsigned int)(basetime/loopduration);
				}
				else
					starttime = loopduration = 0;
				for (ev = anim->events; ; )
				{
					//be careful to use as consistent timings as we can
					timestamp = starttime + ev->timestamp;
					if (timestamp >= targettime)
						break;	//this is in the future.
					if (timestamp >= basetime)
					{
						G_FLOAT(OFS_PARM0) = timestamp;
						G_INT(OFS_PARM1) = ev->code;
						G_INT(OFS_PARM2) = PR_TempString(prinst, ev->data);
						PR_ExecuteProgram(prinst, callback);
					}

					ev = ev->next;
					if (!ev)
					{
						if (loopduration)
							ev = anim->events;
						else
							break;	//animation ends here, so no more events possible
						starttime += loopduration;
					}
				}
			}
		}
#ifdef HALFLIFEMODELS
		else	//actually this is a generic version that would work for iqm etc too, but is less efficient due to repeated lookups. oh well.
		{
			int ev, code;
			char *data;
			float loopduration;
			qboolean looping;
			int act;

			if (Mod_FrameInfoForNum(mod, 0, frame, &data, &code, &loopduration, &looping, &act))
			{
				if (looping && loopduration)
					starttime = loopduration*(unsigned int)(basetime/loopduration);
				else
					starttime = loopduration = 0;
				for (ev = 0; ; ev++)
				{
					if (!Mod_GetModelEvent(mod, frame, ev, &timestamp, &code, &data))
					{
						if (looping && Mod_GetModelEvent(mod, frame, 0, &timestamp, &code, &data))
						{
							ev = 0;
							starttime += loopduration;
						}
						else
							break;	//end of anim
					}

					//be careful to use as consistent timings as we can...
					timestamp += starttime;
					if (timestamp >= targettime)
						break;	//this is in the future.
					if (timestamp >= basetime)
					{
						G_FLOAT(OFS_PARM0) = timestamp;
						G_INT(OFS_PARM1) = code;
						G_INT(OFS_PARM2) = PR_TempString(prinst, data);
						PR_ExecuteProgram(prinst, callback);
					}
				}
			}
		}
#endif
	}
	G_FLOAT(OFS_PARM2) = targettime;
}

//float(float modidx, float framenum, __inout float basetime, float targettime, __out int code, __out string data)
void QCBUILTIN PF_getnextmodelevent (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	unsigned int modelindex = G_FLOAT(OFS_PARM0);
	unsigned int frame = G_FLOAT(OFS_PARM1);
	float basetime = G_FLOAT(OFS_PARM2);
	float targettime = G_FLOAT(OFS_PARM3);
	model_t *mod = w->Get_CModel(w, modelindex);
	float starttime, timestamp;
	//default return values
	G_FLOAT(OFS_RETURN) = false;
	G_FLOAT(OFS_PARM2) = targettime;
	G_INT(OFS_PARM4) = 0;
	G_INT(OFS_PARM5) = 0;

	if (mod)
	{
		if (mod->type == mod_alias)
		{	//slightly more optimised path that is kinda redundant, but w/e
			galiasinfo_t *ga = Mod_Extradata(mod);
			galiasanimation_t *anim = ga->ofsanimations + frame;
			galiasevent_t *ev;
			float loopduration;
			if (frame >= (unsigned int)ga->numanimations || !anim->events)
				return;
			if (anim->loop)
			{
				loopduration = anim->rate * anim->numposes;
				starttime = loopduration*(unsigned int)(basetime/loopduration);
			}
			else
				starttime = loopduration = 0;
			for (ev = anim->events; ; )
			{
				//be careful to use as consistent timings as we can
				timestamp = starttime + ev->timestamp;
				if (timestamp > targettime)
					break;	//this is in the future.
				if (timestamp > basetime)
				{
					G_FLOAT(OFS_RETURN) = true;
					G_FLOAT(OFS_PARM2) = timestamp;
					G_INT(OFS_PARM4) = ev->code;
					G_INT(OFS_PARM5) = PR_TempString(prinst, ev->data);
					return;
				}

				ev = ev->next;
				if (!ev)
				{
					if (loopduration)
						ev = anim->events;
					else
						return;	//animation ended here, so no more events
					starttime += loopduration;
				}
			}
		}
#ifdef HALFLIFEMODELS
		else	//actually this is a generic version that would work for iqm etc too, but is less efficient due to repeated lookups. oh well.
		{
			int ev, code;
			char *data;
			float loopduration;
			qboolean looping;
			int act;

			if (!Mod_FrameInfoForNum(mod, 0, frame, &data, &code, &loopduration, &looping, &act))
				return; //invalid frame

			if (looping && loopduration)
				starttime = loopduration*(unsigned int)(basetime/loopduration);
			else
				starttime = loopduration = 0;
			for (ev = 0; ; ev++)
			{
				if (!Mod_GetModelEvent(mod, frame, ev, &timestamp, &code, &data))
				{
					if (looping && Mod_GetModelEvent(mod, frame, 0, &timestamp, &code, &data))
					{
						ev = 0;
						starttime += loopduration;
					}
					else
						break;	//end of anim
				}

				//be careful to use as consistent timings as we can...
				timestamp += starttime;
				if (timestamp > targettime)
					break;	//this is in the future.
				if (timestamp > basetime)
				{
					G_FLOAT(OFS_RETURN) = true;
					G_FLOAT(OFS_PARM2) = timestamp;
					G_INT(OFS_PARM4) = code;
					G_INT(OFS_PARM5) = PR_TempString(prinst, data);
					return;
				}
			}
		}
#endif
	}
}
//float(float modidx, float framenum, int idx, __out float timestamp, __out int code, __out string data)
void QCBUILTIN PF_getmodeleventidx (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	unsigned int modelindex = G_FLOAT(OFS_PARM0);
	unsigned int frame = G_FLOAT(OFS_PARM1);
	int eventindex = G_INT(OFS_PARM2);
	model_t *mod = w->Get_CModel(w, modelindex);
	//default return values
	float timestamp = 0;
	int code = 0;
	char *data = NULL;

	G_FLOAT(OFS_RETURN) = Mod_GetModelEvent(mod, frame, eventindex, &timestamp, &code, &data);
	G_FLOAT(OFS_PARM3) = timestamp;
	G_INT(OFS_PARM4) = code;
	if (data)
		G_INT(OFS_PARM5) = PR_TempString(prinst, data);
	else
		G_INT(OFS_PARM5) = 0;
}

//string(float modidx, float skinnum) skintoname
void QCBUILTIN PF_skintoname (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	unsigned int modelindex = G_FLOAT(OFS_PARM0);
	unsigned int skinnum = G_FLOAT(OFS_PARM1);
	int surfaceidx = 0;
	model_t *mod = w->Get_CModel(w, modelindex);
	const char *n = Mod_SkinNameForNum(mod, surfaceidx, skinnum);

	if (n)
		RETURN_TSTRING(n);
	else
		G_INT(OFS_RETURN) = 0;	//null string (which is also empty in qc)
}
void QCBUILTIN PF_skinforname (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
#ifndef SERVERONLY
	world_t *w = prinst->parms->user;
	unsigned int modelindex = G_FLOAT(OFS_PARM0);
	const char *str = PF_VarString(prinst, 1, pr_globals);
	int surfaceidx = 0;
	model_t *mod = w->Get_CModel(w, modelindex);

	if (mod)
		G_FLOAT(OFS_RETURN) = Mod_SkinNumForName(mod, surfaceidx, str);
	else
#endif
		G_FLOAT(OFS_RETURN) = -1;
}
#endif

