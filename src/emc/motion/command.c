/********************************************************************
* Description: command.c
*   emcmotCommandhandler() takes commands passed from user space and
*   performs various functions based on the value in emcmotCommand->command.
*   For the full list, see the EMCMOT_COMMAND enum in motion.h
*
* pc says:
*
*   Most of the configs would be better off being passed via an ioctl
*   implementation leaving pure realtime data to be handled by
*   emcmotCommandHandler() - This would provide a small performance
*   increase on slower systems.
*
* jmk says:
*
*   Using commands to set config parameters is "undesirable", because
*   of the large amount of code needed for each parameter.  Today you
*   need to do the following to add a single new parameter called foo:
*
*   1)  Add a member 'foo' to the config or joint structure in motion.h
*   2)  Add a command 'EMCMOT_SET_FOO' to the cmd_code_t enum in motion.h
*   3)  Add a field to the command_t struct for the value used by
*       the set command (if there isn't already one that can be used.)
*   4)  Add a case to the giant switch statement in command.c to
*       handle the 'EMCMOT_SET_FOO' command.
*   5)  Write a function emcSetFoo() in taskintf.cc to issue the command.
*   6)  Add a prototype for emcSetFoo() to emc.hh
*   7)  Add code to iniaxis.cc (or one of the other inixxx.cc files) to
*       get the value from the INI file and call emcSetFoo().  (Note
*       that each parameter has about 16 lines of code, but the code
*       is identical except for variable/parameter names.)
*   8)  Add more code to iniaxis.cc to write the new value back out
*       to the INI file.
*   After all that, you have the abililty to get a number from the
*   INI file to a structure in shared memory where the motion controller
*   can actually use it.  However, if you want to manipulate that number
*   using NML, you have to do more:
*   9)  Add a #define EMC_SET_FOO_TYPE to emc.hh
*   10) Add a class definition for EMC_SET_FOO to emc.hh
*   11) Add a case to a giant switch statement in emctaskmain.cc to
*       call emcSetFoo() when the NML command is received.  (Actually
*       there are about 6 switch statements that need at least a
*       case label added.
*   12) Add cases to two giant switch statements in emc.cc, associated
*       with looking up and formatting the command.
*
*
*   Derived from a work by Fred Proctor & Will Shackleford
*
* Author:
* License: GPL Version 2
* System: Linux
*
* Copyright (c) 2004 All rights reserved.
********************************************************************/

#include <float.h>
#include <rtapi.h>
#include <rtapi_mutex.h>
#include <rtapi_math.h>
#include <hal.h>
#include <motion_types.h>
#include <posemath.h>

#include "../tp/tp.h"
#include "../tp/tp_debug.h"
#include "motion.h"
#include "mot_priv.h"
#include "motion_struct.h"
#include "homing.h"
#include "axis.h"

// the kinematics module takes the tool offset from here when it can; a
// module written before the call exports no such symbol, and the weak
// reference leaves it NULL rather than refusing to load motion
#pragma weak kinematicsSetTool
// old modules export no kinematicsMachineFrame; keep it optional
#pragma weak kinematicsMachineFrame
// and only modules built on switchkins.c the forward of another type
#pragma weak kinematicsForwardOf


#define ABS(x) (((x) < 0) ? -(x) : (x))

// Mark strings for translation, but defer translation to userspace
#define _(s) (s)

extern int motion_num_spindles;

static int rehomeAll;

/* ===== BEGIN PLANNER_SWITCH_DEFER (reversible) =====================================
 * Deferred PLANNER_TYPE switching. Switching 0<->1 mid-motion causes an acceleration
 * discontinuity (the very thing the S-curve planner exists to avoid), so a switch
 * requested while the coordinated TP queue is busy is LATCHED here and applied later,
 * once motion is idle, by emcmotApplyPendingPlannerType() (called once per servo cycle
 * from emcmotController()). It never aborts motion. When idle, the switch is instant.
 * To revert this feature entirely: delete the three PLANNER_SWITCH_DEFER blocks in
 * command.c, the declaration in mot_priv.h, and the call in control.c; then restore
 * the original EMCMOT_SET_PLANNER_TYPE handler body (see ORIGINAL note in that block). */
static int planner_type_switch_pending = 0;  /* 1 = a deferred switch is queued */
static int planner_type_pending_value  = 0;   /* requested type (0/1), applied at idle */

/* True when the coordinated trajectory queue is idle (safe to switch planner type). */
static int planner_switch_motion_idle(void)
{
    return tpIsDone(&emcmotInternal->coord_tp)
        && (tpQueueDepth(&emcmotInternal->coord_tp) == 0);
}

/* Apply a latched planner-type switch once motion has gone idle. Called every servo
 * cycle from emcmotController(). No-op unless a switch is pending and the queue is idle. */
void emcmotApplyPendingPlannerType(void)
{
    if (!planner_type_switch_pending) {
        return;
    }
    if (planner_switch_motion_idle()) {
        emcmotStatus->planner_type = planner_type_pending_value;
        planner_type_switch_pending = 0;
        rtapi_print_msg(RTAPI_MSG_INFO,
            "planner switch applied (type %d)", planner_type_pending_value);
    }
}
/* ===== END PLANNER_SWITCH_DEFER ==================================================== */

/* the inverse once, for an endpoint, run to a fixed point: some modules
   read the joints they are handed (a nutating head takes its rotary angles
   from them), so one pass from a stale seed answers for the wrong angles,
   and running again from its own answer settles it */
static int inverse_settled(EmcPose *pos, double *joints,
                           KINEMATICS_INVERSE_FLAGS *iflags,
                           KINEMATICS_FORWARD_FLAGS *fflags)
{
    int pass, j;

    for (pass = 0; pass < 8; pass++) {
	double prev[EMCMOT_MAX_JOINTS], worst = 0.0;
	for (j = 0; j < EMCMOT_MAX_JOINTS; j++) { prev[j] = joints[j]; }
	if (kinematicsInverse(pos, joints, iflags, fflags) != 0) { return -1; }
	for (j = 0; j < NO_OF_KINS_JOINTS; j++) { worst = fmax(worst, fabs(joints[j] - prev[j])); }
	if (worst < 1e-9) { break; }
    }
    return 0;
}

/* An end of a line on another kinematics type: that type's forward of the
   joints, the angles put on the turn the interpreter gave, so that a rotary
   goes the way the program asked.  -1 where the forward fails, or where it
   puts the joints off the pose the interpreter has there: the queue does
   not end where the interpreter thinks, or the tool is not the one it
   solved with. */
static int path_end_pose(int type, const double *joint, const EmcPose *asked, EmcPose *pose)
{
    const double tol = 1e-4;
    KINEMATICS_FORWARD_FLAGS ff = 0;
    KINEMATICS_INVERSE_FLAGS inv = 0;
    double *angle[3] = { &pose->a, &pose->b, &pose->c };
    const double want[3] = { asked->a, asked->b, asked->c };

    *pose = *asked;
    if (!kinematicsForwardOf || kinematicsForwardOf(type, joint, pose, &ff, &inv) != 0) {
        return -1;
    }
    for (int k = 0; k < 3; k++) {
        *angle[k] += 360.0 * floor((want[k] - *angle[k]) / 360.0 + 0.5);
    }
    if (fabs(pose->tran.x - asked->tran.x) > tol || fabs(pose->tran.y - asked->tran.y) > tol
        || fabs(pose->tran.z - asked->tran.z) > tol
        || fabs(pose->a - asked->a) > tol || fabs(pose->b - asked->b) > tol
        || fabs(pose->c - asked->c) > tol
        || fabs(pose->u - asked->u) > tol || fabs(pose->v - asked->v) > tol
        || fabs(pose->w - asked->w) > tol) {
        return -1;
    }
    return 0;
}

/* Where the queue leaves the joints, which is the seed an iterative
   inverse wants: the reading runs ahead of the machine, so the joints to
   hand it are not the ones the machine is standing in.  A joint
   interpolated segment knows its own end; the rest take the answer the
   last endpoint checked came out with.  Returns 0, and the joints the
   machine stands in, when there is nothing queued to ask. */
static double planned_joints[EMCMOT_MAX_JOINTS];
static int planned_joints_ok = 0;

static int queue_end_joints(double *joints_out)
{
    int j;

    if (tpGetQueueEndJoints(&emcmotInternal->coord_tp, joints_out)) { return 1; }
    if (planned_joints_ok && tpQueueDepth(&emcmotInternal->coord_tp) > 0) {
        for (j = 0; j < EMCMOT_MAX_JOINTS; j++) { joints_out[j] = planned_joints[j]; }
        return 1;
    }
    for (j = 0; j < EMCMOT_MAX_JOINTS; j++) {
        joints_out[j] = (j < ALL_JOINTS) ? joints[j].pos_cmd : 0.0;
    }
    return 0;
}

/* how far the forward of a joint move's joints may be from the pose they
   were solved for and still place it, as canon checks them */
#define JOINT_POSE_SNAP 1e-6

static int poses_within(const EmcPose *a, const EmcPose *b, double tol)
{
    return fabs(a->tran.x - b->tran.x) <= tol && fabs(a->tran.y - b->tran.y) <= tol
	&& fabs(a->tran.z - b->tran.z) <= tol && fabs(a->a - b->a) <= tol
	&& fabs(a->b - b->b) <= tol && fabs(a->c - b->c) <= tol
	&& fabs(a->u - b->u) <= tol && fabs(a->v - b->v) <= tol && fabs(a->w - b->w) <= tol;
}

/* The rates of a joint interpolated move: the endpoint must be inside the
   joint limits, and every joint that moves needs limits to move within; the
   length is the joint space distance, or path_length for a line on another
   type, and each joint's limits are scaled onto it so that the slowest
   joint sets the pace.  Returns 0, or -1 after
   reporting why not. */
static int joint_line_rates(const double *start, const double *target, int id, double path_length,
                            double *length, double *vmax, double *amax, double *jmax)
{
    int j, bad = 0, moving = 0, jerk_limited = 0;
    double len = 0.0;

    *vmax = *amax = *jmax = 0.0;
    for (j = 0; j < NO_OF_KINS_JOINTS; j++) {
	double d = target[j] - start[j];
	emcmot_joint_t *joint = &joints[j];
	if (!GET_JOINT_ACTIVE_FLAG(joint)) { continue; }
	if (!isfinite(target[j])) {
	    reportError(_("joint interpolated move on line %d gave non-finite joint location on joint %d"), id, j);
	    bad = 1;
	} else if (target[j] > joint->max_pos_limit || target[j] < joint->min_pos_limit) {
	    reportError(_("joint interpolated move on line %d would exceed joint %d's limit"), id, j);
	    bad = 1;
	}
	len += d * d;
    }
    len = path_length > 0.0 ? path_length : sqrt(len);
    for (j = 0; j < NO_OF_KINS_JOINTS && !bad; j++) {
	double d = fabs(target[j] - start[j]);
	emcmot_joint_t *joint = &joints[j];
	if (!GET_JOINT_ACTIVE_FLAG(joint) || d < TP_POS_EPSILON) { continue; }
	if (joint->vel_limit <= 0.0 || joint->acc_limit <= 0.0) {
	    reportError(_("joint interpolated move on line %d: joint %d has no velocity or acceleration limit"), id, j);
	    bad = 1;
	    break;
	}
	if (!moving || joint->vel_limit * len / d < *vmax) { *vmax = joint->vel_limit * len / d; }
	if (!moving || joint->acc_limit * len / d < *amax) { *amax = joint->acc_limit * len / d; }
	if (joint->jerk_limit > 0.0) {
	    if (!jerk_limited || joint->jerk_limit * len / d < *jmax) { *jmax = joint->jerk_limit * len / d; }
	    jerk_limited = 1;
	}
	moving = 1;
    }
    /* nothing moves: any rate finishes it */
    if (!moving) { *vmax = *amax = 1.0; }
    *length = len;
    return bad ? -1 : 0;
}

/* A joint interpolated move queued behind others was planned from the
   joints the queue was guessed to end on, the inverse at the last endpoint
   seeded from the one before.  The servo seeds every point from the last
   and can end on another solution of the same pose (beside a pole), so
   before the move runs its start is checked against the joints held and
   replanned from them; a different pose there is refused.  The move is
   entered from rest, so the replan changes nothing else. */
#define JOINT_RESYNC_HAIR 1e-9

void emcmotJointLineResync(void)
{
    double start[EMCMOT_MAX_JOINTS], target[EMCMOT_MAX_JOINTS], held[EMCMOT_MAX_JOINTS];
    double length, vmax, amax, jmax, worst = 0.0;
    KINEMATICS_FORWARD_FLAGS ff = 0;
    KINEMATICS_INVERSE_FLAGS ifl = 0;
    EmcPose planned, now;
    int n, j;

    n = tpPeekJointStart(&emcmotInternal->coord_tp, start, target, &planned);
    if (n <= 0) { return; }
    for (j = 0; j < n; j++) {
	held[j] = joints[j].coarse_pos;
	worst = fmax(worst, fabs(held[j] - start[j]));
    }
    if (worst < JOINT_RESYNC_HAIR) { return; }
    now = planned;
    /* a forward that cannot answer here, as an iterating one may at a
       singularity, leaves the move as planned */
    if (kinematicsForward(held, &now, &ff, &ifl) != 0) { return; }
    if (!poses_within(&now, &planned, JOINT_POSE_SNAP)) {
	reportError(_("joint interpolated move: the joints held do not place the pose it was planned from"));
	tpAbort(&emcmotInternal->coord_tp);
	SET_MOTION_ERROR_FLAG(1);
	return;
    }
    if (joint_line_rates(held, target, emcmotStatus->id, 0.0, &length, &vmax, &amax, &jmax) != 0
	|| tpRebaseJointStart(&emcmotInternal->coord_tp, held, planned, vmax, vmax, amax, jmax) != 0) {
	tpAbort(&emcmotInternal->coord_tp);
	SET_MOTION_ERROR_FLAG(1);
	return;
    }
    rtapi_print_msg(RTAPI_MSG_DBG, "joint interpolated move replanned from the joints held, %g off\n", worst);
}

/* limits_ok() returns 1 if none of the hard limits are set,
   0 if any are set. Called on a linear and circular move. */
STATIC int limits_ok(void)
{
    int joint_num;
    emcmot_joint_t *joint;

    for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
	/* point to joint data */
	joint = &joints[joint_num];
	if (!GET_JOINT_ACTIVE_FLAG(joint)) {
	    /* if joint is not active, don't even look at its limits */
	    continue;
	}

	if (GET_JOINT_PHL_FLAG(joint) || GET_JOINT_NHL_FLAG(joint)) {
	    return 0;
	}
    }

    return 1;
}

/* check the value of the joint and velocity against current position,
   returning 1 (okay) if the request is to jog off the limit, 0 (bad)
   if the request is to jog further past a limit. */
STATIC int joint_jog_ok(int joint_num, double vel)
{
    emcmot_joint_t *joint;
    int neg_limit_override, pos_limit_override;

    /* point to joint data */
    joint = &joints[joint_num];
    /* are any limits for this joint overridden? */
    neg_limit_override = emcmotStatus->overrideLimitMask & ( 1 << (joint_num*2));
    pos_limit_override = emcmotStatus->overrideLimitMask & ( 2 << (joint_num*2));
    if ( neg_limit_override && pos_limit_override ) {
	/* both limits have been overridden at the same time.  This
	   happens only when they both share an input, but means it
	   is impossible to know which direction is safe to move.  So
	   we skip the following tests... */
	return 1;
    }
    if (joint_num < 0 || joint_num >= ALL_JOINTS) {
	reportError(_("Can't jog invalid joint number %d."), joint_num);
	return 0;
    }
    if (vel > 0.0 && GET_JOINT_PHL_FLAG(joint)) {
	reportError(_("Can't jog joint %d further past max hard limit."),
	    joint_num);
	return 0;
    }
    if (vel < 0.0 && GET_JOINT_NHL_FLAG(joint)) {
	reportError(_("Can't jog joint %d further past min hard limit."),
	    joint_num);
	return 0;
    }
    refresh_jog_limits(joint,joint_num);
    if ( vel > 0.0 && (joint->pos_cmd > joint->max_jog_limit) ) {
	reportError(_("Can't jog joint %d further past max soft limit."),
	    joint_num);
	return 0;
    }
    if ( vel < 0.0 && (joint->pos_cmd < joint->min_jog_limit) ) {
	reportError(_("Can't jog joint %d further past min soft limit."),
	    joint_num);
	return 0;
    }
    /* okay to jog */
    return 1;
}

/* Jogs limits change, based on whether the machine is homed or
   or not.  If not homed, the limits are relative to the current
   position by +/- the full range of travel.  Once homed, they
   are absolute.

   homing api requires joint_num
*/
void refresh_jog_limits(emcmot_joint_t *joint, int joint_num)
{
    double range;

    if (get_homed(joint_num) ) {
	/* if homed, set jog limits using soft limits */
	joint->max_jog_limit = joint->max_pos_limit;
	joint->min_jog_limit = joint->min_pos_limit;
    } else {
	/* not homed, set limits based on current position */
	range = joint->max_pos_limit - joint->min_pos_limit;
	joint->max_jog_limit = joint->pos_fb + range;
	joint->min_jog_limit = joint->pos_fb - range;
    }
}

void apply_spindle_limits(spindle_status_t *s){
    if (s->speed > 0) {
        if (s->speed > s->max_pos_speed) s->speed = s->max_pos_speed;
        if (s->speed < s->min_pos_speed) s->speed = s->min_pos_speed;
    } else if (s->speed < 0) {
        if (s->speed < s->min_neg_speed) s->speed = s->min_neg_speed;
        if (s->speed > s->max_neg_speed) s->speed = s->max_neg_speed;
    }
}


/* The [AXIS_L] box is the machine frame envelope: the carriage, or the
   flange, in machine coordinates, the frame that does not move when the
   head tilts or a tool is loaded.  Where the module names its machine
   frame type, the endpoint's joints go through that type's forward and
   the box is read there, whatever type is in force; a module that names
   none keeps the box on the world of the type in force, as before.  A
   parallel machine's struts moved as joints, under a type that does not
   follow the platform, have no box: their joint limits apply.
   Returns non-zero when the endpoint is inside the box, and reports each
   letter outside it. */
STATIC int box_ok(const double *joint_pos, const EmcPose *pos, int id, const char *move_type)
{
    EmcPose frame = *pos;     /* the estimate in, and the fallback */
    int failing_axes[EMCMOT_MAX_AXIS];
    double targets[EMCMOT_MAX_AXIS];
    const char axis_letters[] = "XYZABCUVW";
    int axis_num, in_box = 1;

    if (EMCMOT_MAX_AXIS != 9) {
        rtapi_print_msg(RTAPI_MSG_ERR, "BUG: %s(): invalid number of axes defined", __func__);
        return 1;
    }
    switch (kinematicsMachineFrame ? kinematicsMachineFrame(joint_pos, &frame) : -1) {
    case -2:
        reportError(_("%s move on line %d cannot be placed in the machine frame"),
                    move_type, id);
        return 0;
    case 1:
        return 1;
    }
    targets[0] = frame.tran.x;
    targets[1] = frame.tran.y;
    targets[2] = frame.tran.z;
    targets[3] = frame.a;
    targets[4] = frame.b;
    targets[5] = frame.c;
    targets[6] = frame.u;
    targets[7] = frame.v;
    targets[8] = frame.w;
    axis_check_constraints(targets, failing_axes);
    for (axis_num = 0; axis_num < EMCMOT_MAX_AXIS; axis_num += 1) {
        if (failing_axes[axis_num] == -1) {
            reportError(_("%s move on line %d would exceed %c's %s limit"),
                        move_type, id, axis_letters[axis_num], _("negative"));
            in_box = 0;
        }
        if (failing_axes[axis_num] == 1) {
            reportError(_("%s move on line %d would exceed %c's %s limit"),
                        move_type, id, axis_letters[axis_num], _("positive"));
            in_box = 0;
        }
    }
    return in_box;
}

/* inRange() returns non-zero if the position lies within the joint
   limits and the [AXIS_L] box, or 0 if not.  It also reports an error for
   each limit violation.  It's possible to get more than one violation per
   move. */
STATIC int inRange(EmcPose pos, int id, char *move_type)
{
    double joint_pos[EMCMOT_MAX_JOINTS];
    int joint_num;
    emcmot_joint_t *joint;
    int in_range = 1;

    /* start the inverse from where the queue leaves the joints */
    queue_end_joints(joint_pos);

    /* now fill in with real values, for joints that are used */
    if (inverse_settled(&pos, joint_pos, &iflags, &fflags) != 0)
    {
	reportError(_("%s move on line %d fails kinematicsInverse"),
		    move_type, id);
	planned_joints_ok = 0;
	return 0;
    }

    /* the box, read where the joints put the machine frame */
    if (!box_ok(joint_pos, &pos, id, move_type)) { in_range = 0; }

    /* and the joints within their limits */
    for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
	/* point to joint data */
	joint = &joints[joint_num];

	if (!GET_JOINT_ACTIVE_FLAG(joint)) {
	    /* if joint is not active, don't even look at its limits */
	    continue;
	}
	if(!isfinite(joint_pos[joint_num]))
	{
	    reportError(_("%s move on line %d gave non-finite joint location on joint %d"),
		    move_type, id, joint_num);
	    in_range = 0;
	    continue;
	}
	if (joint_pos[joint_num] > joint->max_pos_limit) {
            in_range = 0;
	    reportError(_("%s move on line %d would exceed joint %d's positive limit max:[%f]"),
			move_type, id, joint_num, joint->max_pos_limit);
        }

        if (joint_pos[joint_num] < joint->min_pos_limit) {
	    in_range = 0;
	    reportError(_("%s move on line %d would exceed joint %d's negative limit min:[%f]"),
			move_type, id, joint_num, joint->min_pos_limit);
	}
    }

    /* an endpoint on its way to the queue is where the next one starts
       from; a refused one leaves the queue as it was */
    if (in_range) {
	for (joint_num = 0; joint_num < EMCMOT_MAX_JOINTS; joint_num++) {
	    planned_joints[joint_num] = joint_pos[joint_num];
	}
	planned_joints_ok = 1;
    }
    return in_range;
}

/* legacy note:
   clearHomes() will clear the homed flags for joints that have moved
   since homing, outside coordinated control, for machines with no
   forward kinematics. This is used in conjunction with the rehomeAll
   flag, which is set for any coordinated move that in general will
   result in all joints moving. The flag is consulted whenever a joint
   is jogged in joint mode, so that either its flag can be cleared if
   no other joints have moved, or all have to be cleared.

   NOTE: dubious usefulness (inverse-only kins etc.)
*/
void clearHomes(int joint_num)
{
    int n;
    if (emcmotConfig->kinType == KINEMATICS_INVERSE_ONLY) {
	if (rehomeAll) {
	    for (n = 0; n < ALL_JOINTS; n++) {
                set_unhomed(n,emcmotStatus->motion_state);
	    }
	} else {
            set_unhomed(joint_num,emcmotStatus->motion_state);
	}
    }
}

void emcmotSetRotaryUnlock(int jnum, int unlock) {
    if (NULL == emcmot_hal_data->joint[jnum].unlock) {
        reportError(
        "emcmotSetRotaryUnlock(): No unlock pin configured for joint %d\n"
        "   Use motmod parameter: unlock_joints_mask=%X",
        jnum,1<<jnum);
        return;
    }
    hal_set_bool(emcmot_hal_data->joint[jnum].unlock, unlock);
}

int emcmotGetRotaryIsUnlocked(int jnum) {
    static int gave_message = 0;
    if (NULL == emcmot_hal_data->joint[jnum].unlock) {
        if (!gave_message) {
            reportError(
            "emcmotGetRotaryUnlocked(): No unlock pin configured for joint %d\n"
            "   Use motmod parameter: unlock_joints_mask=%X'",
            jnum,1<<jnum);
        }
        gave_message = 1;
        return 0;
    }
    return hal_get_bool(emcmot_hal_data->joint[jnum].is_unlocked);
}

/*! \function emcmotDioWrite()

  sets or clears a HAL DIO pin,
  pins get exported at runtime

  index is valid from 0 to emcmotConfig->num_dio <= EMCMOT_MAX_DIO, defined in emcmotcfg.h

*/
void emcmotDioWrite(int index, char value)
{
    if ((index >= emcmotConfig->numDIO) || (index < 0)) {
	rtapi_print_msg(RTAPI_MSG_ERR, "ERROR: index out of range, %d not in [0..%d] (increase num_dio/EMCMOT_MAX_DIO=%d)\n", index, emcmotConfig->numDIO, EMCMOT_MAX_DIO);
    } else {
	hal_set_bool(emcmot_hal_data->synch_do[index], value != 0);
    }
}

/*! \function emcmotAioWrite()

  sets or clears a HAL AIO pin,
  pins get exported at runtime

  index is valid from 0 to emcmotConfig->num_aio <= EMCMOT_MAX_AIO, defined in emcmotcfg.h

*/
void emcmotAioWrite(int index, double value)
{
    if ((index >= emcmotConfig->numAIO) || (index < 0)) {
	rtapi_print_msg(RTAPI_MSG_ERR, "ERROR: index out of range, %d not in [0..%d] (increase num_aio/EMCMOT_MAX_AIO=%d)\n", index, emcmotConfig->numAIO, EMCMOT_MAX_AIO);
    } else {
        hal_set_real(emcmot_hal_data->analog_output[index], value);
    }
}

STATIC int is_feed_type(int motion_type)
{
    switch(motion_type) {
    case EMC_MOTION_TYPE_ARC:
    case EMC_MOTION_TYPE_FEED:
    case EMC_MOTION_TYPE_PROBING:
        return 1;
    default:
        rtapi_print_msg(RTAPI_MSG_ERR, "Internal error: unhandled motion type %d\n", motion_type);
        /* Fallthrough */
    case EMC_MOTION_TYPE_TOOLCHANGE:
    case EMC_MOTION_TYPE_TRAVERSE:
    case EMC_MOTION_TYPE_INDEXROTARY:
        return 0;
    }
}


/*
  emcmotCommandHandler() is called each main cycle to read the
  shared memory buffer

  This function runs with the emcmotCommand struct locked.
  */
void emcmotCommandHandler_locked(void *arg, long servo_period)
{
    (void)arg;
    int joint_num, spindle_num;
    int n,s0,s1;
    emcmot_joint_t *joint;
    double tmp1;
    emcmot_comp_entry_t *comp_entry;
    char issue_atspeed = 0;
    int abort = 0;
    char* emsg = "";

    if (emcmotCommand->commandNum != emcmotStatus->commandNumEcho) {
	/* increment head count-- we'll be modifying emcmotStatus */
	rtapi_seqlock_write_begin(&emcmotStatus->head);
	rtapi_seqlock_write_begin(&emcmotInternal->head);

	/* got a new command-- echo command and number... */
	emcmotStatus->commandHeartbeat = emcmotStatus->heartbeat;
	emcmotStatus->commandEcho = emcmotCommand->command;
	emcmotStatus->commandNumEcho = emcmotCommand->commandNum;

	/* clear status value by default */
	emcmotStatus->commandStatus = EMCMOT_COMMAND_OK;

	/* ...and process command */

        joint = 0;
        joint_num = emcmotCommand->joint;

//-----------------------------------------------------------------------------
// joints_axes test for unexpected conditions
// example: non-cooperating guis
// example: attempt to jog locking indexer axis letter
        if (   emcmotCommand->command == EMCMOT_JOG_CONT
            || emcmotCommand->command == EMCMOT_JOG_INCR
           ) {
           if (GET_MOTION_TELEOP_FLAG() && (emcmotCommand->axis < 0)) {
               emsg = "command.com teleop: unexpected negative axis_num";
               if (joint_num >= 0) {
                   emsg = "Mode is TELEOP, cannot jog joint";
               }
               abort = 1;
           }
           if (!GET_MOTION_TELEOP_FLAG() && joint_num < 0) {
               emsg = "command.com !teleop: unexpected negative joint_num";
               if (emcmotCommand->axis >= 0) {
                   emsg = "Mode is NOT TELEOP, cannot jog axis coordinate";
               }
               abort = 1;
           }
           if (   !GET_MOTION_TELEOP_FLAG()
               && (joint_num >= ALL_JOINTS || joint_num <  0)
              ) {
               rtapi_print_msg(RTAPI_MSG_ERR,
                    "Joint jog requested for undefined joint number=%d (min=0,max=%d)",
                    joint_num,ALL_JOINTS-1);
               return;
           }
           if (GET_MOTION_TELEOP_FLAG()) {
                if ( (emcmotCommand->axis >= 0) && (axis_get_locking_joint(emcmotCommand->axis) >= 0) ) {
                    rtapi_print_msg(RTAPI_MSG_ERR,
                    "Cannot jog a locking indexer AXIS_%c,joint_num=%d\n",
                    "XYZABCUVW"[emcmotCommand->axis], axis_get_locking_joint(emcmotCommand->axis));
                    return;
                }
           }
        }
        if (abort) {
          switch (emcmotCommand->command) {
          case EMCMOT_JOG_CONT:
               rtapi_print_msg(RTAPI_MSG_ERR,"JOG_CONT %s\n",emsg);
               break;
          case EMCMOT_JOG_INCR:
               rtapi_print_msg(RTAPI_MSG_ERR,"JOG_INCR %s\n",emsg);
               break;
          default: break;
          }
          return;
        }

        if (joint_num >= 0 && joint_num < ALL_JOINTS) {
            joint = &joints[joint_num];
            if (   (   emcmotCommand->command == EMCMOT_JOG_CONT
                    || emcmotCommand->command == EMCMOT_JOG_INCR
                   )
                && !(GET_MOTION_TELEOP_FLAG())
                && get_home_is_synchronized(joint_num)
                && !get_homing_is_active()
               ) {
                  if (emcmotConfig->kinType == KINEMATICS_IDENTITY) {
                      rtapi_print_msg(RTAPI_MSG_ERR,
                      "Homing is REQUIRED to jog requested coordinate\n"
                      "because joint (%d) home_sequence is synchronized (%d)\n"
                      ,joint_num,get_home_sequence(joint_num));
                  } else {
                      rtapi_print_msg(RTAPI_MSG_ERR,
                      "Cannot jog joint %d because home_sequence is synchronized (%d)\n"
                      ,joint_num,get_home_sequence(joint_num));
                  }
                  return;
            }
        }
	switch (emcmotCommand->command) {
	case EMCMOT_ABORT:
	    /* abort motion */
	    /* can happen at any time */
	    /* this command attempts to stop all machine motion. it looks at
	       the current mode and acts accordingly, if in teleop mode, it
	       sets the desired velocities to zero, if in coordinated mode,
	       it calls the traj planner abort function (don't know what that
	       does yet), and if in free mode, it disables the free mode traj
	       planners which stops joint motion */
	    rtapi_print_msg(RTAPI_MSG_DBG, "ABORT");
	    /* the override release is queued behind the cycle, drop it here */
	    emcmotStatus->enables_new &= ~SS_LOCKED;
	    /* check for coord or free space motion active */
	    if (GET_MOTION_TELEOP_FLAG()) {
                axis_jog_abort_all(0);
	    } else if (GET_MOTION_COORD_FLAG()) {
		/* If motion was being held waiting for spindle at-speed, the
		   operator most likely aborted because the machine sat idle
		   with no obvious reason. Tell them why, loudly. A wait that
		   never released after a spindle stop almost always means
		   spindle.N.at-speed is not wired, or does not go true once the
		   spindle has actually stopped. */
		if (MOTION_ID_VALID(emcmotInternal->coord_tp.spindle.waiting_for_atspeed)) {
			for (spindle_num = 0; spindle_num < emcmotConfig->numSpindles; spindle_num++) {
				if (emcmotStatus->spindle_status[spindle_num].state == 0 && !emcmotStatus->spindle_status[spindle_num].at_speed) {
					reportError(_("Aborted while waiting for spindle %d at-speed after a spindle stop. "
						"Check that spindle.%d.at-speed is connected and goes true once the spindle has stopped."),
						spindle_num, spindle_num);
					break;
				}
			}
		}
		tpAbort(&emcmotInternal->coord_tp);
	    } else {
		for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
		    /* point to joint struct */
		    joint = &joints[joint_num];
		    /* tell joint planner to stop */
		    joint->free_tp.enable = 0;
		    /* stop homing if in progress */
		    if ( ! get_home_is_idle(joint_num)) {
			do_cancel_homing(joint_num);
		    }
		}
	    }
            SET_MOTION_ERROR_FLAG(0);
	    /* clear joint errors (regardless of mode) */
	    for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
		/* point to joint struct */
		joint = &joints[joint_num];
		/* update status flags */
		SET_JOINT_ERROR_FLAG(joint, 0);
		SET_JOINT_FAULT_FLAG(joint, 0);
	    }
	    emcmotStatus->paused = 0;
	    /* Drop any pending at-speed barrier so it can't strand a later move. */
	    emcmotStatus->atspeed_next_feed = 0;
	    // Clear pins on abort so tests see a clean state
		if (emcmot_hal_data) {
				hal_set_real(emcmot_hal_data->interp_arc_radius, 0.0);
				hal_set_real(emcmot_hal_data->interp_arc_center_x, 0.0);
				hal_set_real(emcmot_hal_data->interp_arc_center_y, 0.0);
				hal_set_real(emcmot_hal_data->interp_arc_center_z, 0.0);
				hal_set_real(emcmot_hal_data->interp_straight_heading, 0.0);
				hal_set_real(emcmot_hal_data->interp_normal_heading, 0.0);
				hal_set_bool(emcmot_hal_data->iscircle, 0);
		}
	    break;

	case EMCMOT_JOG_ABORT:
	    /* abort one joint number or axis number */
	    /* can happen at any time */
	    rtapi_print_msg(RTAPI_MSG_DBG, "JOG_ABORT: %i", joint_num);
	    if (GET_MOTION_TELEOP_FLAG()) {
	        /* tell teleop planner to stop */
	        if ((emcmotCommand->axis >= 0) && (emcmotCommand->axis < EMCMOT_MAX_AXIS)) {
	            axis_jog_abort(emcmotCommand->axis, 0);
	        }
	    } else {
	        if (joint == 0) { break; }
	        /* tell joint planner to stop */
	        joint->free_tp.enable    = 0;
	        joint->kb_jjog_active    = 0;
	        joint->wheel_jjog_active = 0;
	        /* stop homing if in progress */
	        if ( !get_home_is_idle(joint_num) ) {
	            do_cancel_homing(joint_num);
	        }
	        /* update status flags */
	        SET_JOINT_ERROR_FLAG(joint, 0);
	    }
	    break;

	case EMCMOT_FREE:
            axis_jog_abort_all(0);
	    /* change the mode to free mode motion (joint mode) */
	    /* can be done at any time */
	    /* this code doesn't actually make the transition, it merely
	       requests the transition by clearing a couple of flags */
	    /* reset the emcmotInternal->coordinating flag to defer transition
	       to controller cycle */
	    rtapi_print_msg(RTAPI_MSG_DBG, "FREE");
	    emcmotInternal->coordinating = 0;
	    emcmotInternal->teleoperating = 0;
	    break;

	case EMCMOT_COORD:
	    /* change the mode to coordinated axis motion */
	    /* can be done at any time */
	    /* this code doesn't actually make the transition, it merely
	       tests a condition and then sets a flag requesting the
	       transition */
	    /* set the emcmotInternal->coordinating flag to defer transition to
	       controller cycle */

	    rtapi_print_msg(RTAPI_MSG_DBG, "COORD");
	    emcmotInternal->coordinating = 1;
	    emcmotInternal->teleoperating = 0;
	    if (emcmotConfig->kinType != KINEMATICS_IDENTITY) {
		if (!get_allhomed()) {
		    reportError
			(_("all joints must be homed before going into coordinated mode"));
		    emcmotInternal->coordinating = 0;
		    break;
		}
	    }
	    break;

	case EMCMOT_TELEOP:
	    rtapi_print_msg(RTAPI_MSG_DBG, "TELEOP");
            switch_to_teleop_mode();
	    break;

	case EMCMOT_SET_NUM_JOINTS:
	    /* set the global NUM_JOINTS, which must be between 1 and
	       EMCMOT_MAX_JOINTS, inclusive.
	       Called  by task using [KINS]JOINTS= which is typically
	       the same value as the motmod num_joints= parameter
	    */
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_NUM_JOINTS %d", emcmotCommand->joint);
	    if (( emcmotCommand->joint <= 0 ) ||
		( emcmotCommand->joint > EMCMOT_MAX_JOINTS )) {
		break;
	    }
	    ALL_JOINTS = emcmotCommand->joint;
	    break;

	case EMCMOT_SET_NUM_SPINDLES:
	    /* set the global NUM_SPINDLES, which must be between 1 and
	       EMCMOT_MAX_SPINDLES, inclusive and less than or equal to
	       the number of spindles configured for the motion module
	       (motion_num_spindles)
	    */
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_NUM_SPINDLES %d", emcmotCommand->spindle);
	    emcmot_config_change();
	    if (   emcmotCommand->spindle > motion_num_spindles
	        || emcmotCommand->spindle <= 0
	        || emcmotCommand->spindle > EMCMOT_MAX_SPINDLES
	       ) {
	        reportError("Problem:\n"
	                    "  motmod configured for %d spindles\n"
	                    "  but command requests %d spindles\n"
	                    "  Using: %d spindles",
	                    motion_num_spindles,
	                    emcmotCommand->spindle,
	                    motion_num_spindles
	                   );
	        emcmotConfig->numSpindles = motion_num_spindles;
	    } else {
	        emcmotConfig->numSpindles = emcmotCommand->spindle;
	    }
	    break;

	case EMCMOT_SET_WORLD_HOME:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_WORLD_HOME");
	    emcmotStatus->world_home = emcmotCommand->pos;
	    break;

	case EMCMOT_SET_JOINT_HOMING_PARAMS:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_JOINT_HOMING_PARAMS %d", joint_num);
	    emcmot_config_change();
	    if (joint == 0) {
		break;
	    }
	    joint->home_shared_limits =
	        (emcmotCommand->flags & HOME_IGNORE_LIMITS)
	        && (emcmotCommand->flags & HOME_IS_SHARED)
	        && !(emcmotCommand->flags & HOME_ABSOLUTE_ENCODER);
	    set_joint_homing_params(joint_num,
	                            emcmotCommand->offset,
	                            emcmotCommand->home,
	                            emcmotCommand->home_final_vel,
	                            emcmotCommand->search_vel,
	                            emcmotCommand->latch_vel,
	                            emcmotCommand->search_dist,
	                            emcmotCommand->latch_dist,
	                            emcmotCommand->flags,
	                            emcmotCommand->home_sequence,
	                            emcmotCommand->volatile_home
	                           );
	    break;

	case EMCMOT_UPDATE_JOINT_HOMING_PARAMS:
	    rtapi_print_msg(RTAPI_MSG_DBG, "UPDATE_JOINT_HOMING_PARAMS %d", joint_num);
	    emcmot_config_change();
	    if (joint == 0) {
		break;
	    }
	    update_joint_homing_params(joint_num,
	                               emcmotCommand->offset,
	                               emcmotCommand->home,
	                               emcmotCommand->home_sequence
	                               );
	    break;

	case EMCMOT_OVERRIDE_LIMITS:
	    /* this command can be issued with joint < 0 to re-enable
	       limits, but they are automatically re-enabled at the
	       end of the next jog */
	    rtapi_print_msg(RTAPI_MSG_DBG, "OVERRIDE_LIMITS %d", joint_num);
	    if (joint_num < 0) {
		/* don't override limits */
		rtapi_print_msg(RTAPI_MSG_DBG, "override off");
		emcmotStatus->overrideLimitMask = 0;
	    } else {
		rtapi_print_msg(RTAPI_MSG_DBG, "override on");
		emcmotStatus->overrideLimitMask = 0;
		for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
		    /* point at joint data */
		    joint = &joints[joint_num];
		    /* only override limits that are currently tripped */
		    if ( GET_JOINT_NHL_FLAG(joint) ) {
			emcmotStatus->overrideLimitMask |= (1 << (joint_num*2));
		    }
		    if ( GET_JOINT_PHL_FLAG(joint) ) {
			emcmotStatus->overrideLimitMask |= (2 << (joint_num*2));
		    }
		}
	    }
	    emcmotInternal->overriding = 0;
	    for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
		/* point at joint data */
		joint = &joints[joint_num];
		/* clear joint errors */
		SET_JOINT_ERROR_FLAG(joint, 0);
	    }
	    break;

	case EMCMOT_SET_JOINT_MOTOR_OFFSET:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_JOINT_MOTOR_OFFSET %d", joint_num);
	    if(joint == 0) {
		break;
	    }
	    joint->motor_offset = emcmotCommand->motor_offset;
	    break;

	case EMCMOT_SET_JOINT_POSITION_LIMITS:
	    /* set the position limits for the joint */
	    /* can be done at any time */
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_JOINT_POSITION_LIMITS %d", joint_num);
	    emcmot_config_change();
	    if (joint == 0) {
		break;
	    }
	    joint->min_pos_limit = emcmotCommand->minLimit;
	    joint->max_pos_limit = emcmotCommand->maxLimit;
	    break;

	case EMCMOT_SET_JOINT_BACKLASH:
	    /* set the backlash for the joint */
	    /* can be done at any time */
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_JOINT_BACKLASH %d", joint_num);
	    emcmot_config_change();
	    if (joint == 0) {
		break;
	    }
	    joint->backlash = emcmotCommand->backlash;
	    break;

	    /*
	       Max and min ferror work like this: limiting ferror is
	       determined by slope of ferror line, = maxFerror/limitVel ->
	       limiting ferror = maxFerror/limitVel * vel. If ferror <
	       minFerror then OK else if ferror < limiting ferror then OK
	       else ERROR */
	case EMCMOT_SET_JOINT_MAX_FERROR:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_JOINT_MAX_FERROR %d", joint_num);
	    emcmot_config_change();
	    if (joint == 0 || emcmotCommand->maxFerror < 0.0) {
		break;
	    }
	    joint->max_ferror = emcmotCommand->maxFerror;
	    break;

	case EMCMOT_SET_JOINT_MIN_FERROR:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_JOINT_MIN_FERROR %d", joint_num);
	    emcmot_config_change();
	    if (joint == 0 || emcmotCommand->minFerror < 0.0) {
		break;
	    }
	    joint->min_ferror = emcmotCommand->minFerror;
	    break;

	case EMCMOT_JOG_CONT:
	    /* do a continuous jog, implemented as an incremental jog to the
	       limit.  When the user lets go of the button an abort will
	       stop the jog. */
	    rtapi_print_msg(RTAPI_MSG_DBG, "JOG_CONT %d", joint_num);
	    if (!GET_MOTION_ENABLE_FLAG()) {
		reportError(_("Can't jog joint when not enabled."));
		SET_JOINT_ERROR_FLAG(joint, 1);
		break;
	    }
            // cannot jog if jog-inhibit is TRUE
            if (hal_get_bool(emcmot_hal_data->jog_inhibit)){
                    reportError(_("Cannot jog while jog-inhibit is active."));
                break;
            }
	    if ( get_homing_is_active() ) {
		reportError(_("Can't jog any joints while homing."));
		SET_JOINT_ERROR_FLAG(joint, 1);
		break;
	    }
            if (!GET_MOTION_TELEOP_FLAG()) {
	        if (joint->wheel_jjog_active) {
		    /* can't do two kinds of jog at once */
		    break;
	        }
                if (get_home_needs_unlock_first(joint_num) ) {
                    reportError("Can't jog locking joint_num=%d",joint_num);
                    SET_JOINT_ERROR_FLAG(joint, 1);
                    break;
                }
	        /* don't jog further onto limits */
	        if (!joint_jog_ok(joint_num, emcmotCommand->vel)) {
		    SET_JOINT_ERROR_FLAG(joint, 1);
		    break;
	        }
	        /* set destination of jog */
	        refresh_jog_limits(joint,joint_num);
	        if (emcmotCommand->vel > 0.0) {
		    joint->free_tp.pos_cmd = joint->max_jog_limit;
	        } else {
		    joint->free_tp.pos_cmd = joint->min_jog_limit;
	        }
			joint->free_tp.status = 0;
	        /* set velocity of jog */
	        joint->free_tp.max_vel = fabs(emcmotCommand->vel);
	        /* use max joint accel */
	        joint->free_tp.max_acc = joint->acc_limit;
	        /* lock out other jog sources */
	        joint->kb_jjog_active = 1;
	        /* and let it go */
	        joint->free_tp.enable = 1;
                axis_jog_abort_all(0);
	        /*! \todo FIXME - should we really be clearing errors here? */
	        SET_JOINT_ERROR_FLAG(joint, 0);
	        /* clear joints homed flag(s) if we don't have forward kins.
	           Otherwise, a transition into coordinated mode will incorrectly
	           assume the homed position. Do all if they've all been moved
	           since homing, otherwise just do this one */
	        clearHomes(joint_num);
            } else {
                // TELEOP  JOG_CONT
                if (GET_MOTION_ERROR_FLAG()) { break; }
                for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
                    joint = &joints[joint_num];
                    if (joint != 0) { joint->free_tp.enable = 0; }
                }
                axis_jog_cont(emcmotCommand->axis, emcmotCommand->vel, servo_period);
            }
	    break;

	case EMCMOT_JOG_INCR:
	    /* do an incremental jog */
	    rtapi_print_msg(RTAPI_MSG_DBG, "JOG_INCR %d", joint_num);
	    if (!GET_MOTION_ENABLE_FLAG()) {
		reportError(_("Can't jog joint when not enabled."));
		SET_JOINT_ERROR_FLAG(joint, 1);
		break;
	    }
            // cannot jog if jog-inhibit is TRUE
            if (hal_get_bool(emcmot_hal_data->jog_inhibit)){
                    reportError(_("Cannot jog while jog-inhibit is active."));
                break;
            }
	    if ( get_homing_is_active() ) {
		reportError(_("Can't jog any joint while homing."));
		SET_JOINT_ERROR_FLAG(joint, 1);
		break;
	    }
            if (!GET_MOTION_TELEOP_FLAG()) {
	        if (joint->wheel_jjog_active) {
		    /* can't do two kinds of jog at once */
		    break;
	        }
                if (get_home_needs_unlock_first(joint_num) ) {
                    reportError("Can't jog locking joint_num=%d",joint_num);
                    SET_JOINT_ERROR_FLAG(joint, 1);
                    break;
                }
	        /* don't jog further onto limits */
	        if (!joint_jog_ok(joint_num, emcmotCommand->vel)) {
		    SET_JOINT_ERROR_FLAG(joint, 1);
		    break;
	        }
	        /* set target position for jog */
	        if (emcmotCommand->vel > 0.0) {
		    tmp1 = joint->free_tp.pos_cmd + emcmotCommand->offset;
	        } else {
		    tmp1 = joint->free_tp.pos_cmd - emcmotCommand->offset;
	        }
	        /* don't jog past limits */
	        refresh_jog_limits(joint,joint_num);
	        if (tmp1 > joint->max_jog_limit) {
		    break;
	        }
	        if (tmp1 < joint->min_jog_limit) {
		    break;
	        }
	        /* set target position */
	        joint->free_tp.pos_cmd = tmp1;
			joint->free_tp.status = 0;
	        /* set velocity of jog */
	        joint->free_tp.max_vel = fabs(emcmotCommand->vel);
	        /* use max joint accel */
	        joint->free_tp.max_acc = joint->acc_limit;
	        /* lock out other jog sources */
	        joint->kb_jjog_active = 1;
	        /* and let it go */
	        joint->free_tp.enable = 1;
                axis_jog_abort_all(0);
	        SET_JOINT_ERROR_FLAG(joint, 0);
	        /* clear joint homed flag(s) if we don't have forward kins.
	           Otherwise, a transition into coordinated mode will incorrectly
	           assume the homed position. Do all if they've all been moved
	           since homing, otherwise just do this one */
	        clearHomes(joint_num);
            } else {
                // TELEOP JOG_INCR
                if (GET_MOTION_ERROR_FLAG()) { break; }
                axis_jog_incr(emcmotCommand->axis, emcmotCommand->offset, emcmotCommand->vel, servo_period);
                for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
                    joint = &joints[joint_num];
                    if (joint != 0) { joint->free_tp.enable = 0; }
                }
            }
	    break;

	case EMCMOT_SET_TERM_COND:
	    /* sets termination condition for motion emcmotInternal->coord_tp */
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_TERM_COND");
	    tpSetTermCond(&emcmotInternal->coord_tp, emcmotCommand->termCond, emcmotCommand->tolerance);
	    break;

	case EMCMOT_SET_SPINDLESYNC:
		tpSetSpindleSync(&emcmotInternal->coord_tp, emcmotCommand->spindle, emcmotCommand->spindlesync, emcmotCommand->flags, emcmotCommand->angular_offset_degrees);
		break;

	case EMCMOT_SET_LINE:
	    /* emcmotInternal->coord_tp up a linear move */
	    /* requires motion enabled, coordinated mode, not on limits */
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_LINE");
	    if (!GET_MOTION_COORD_FLAG() || !GET_MOTION_ENABLE_FLAG()) {
		reportError(_("need to be enabled, in coord mode for linear move"));
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_COMMAND;
		SET_MOTION_ERROR_FLAG(1);
		break;
	    } else if (!inRange(emcmotCommand->pos, emcmotCommand->id, "Linear")) {
		reportError(_("invalid params in linear command"));
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		tpAbort(&emcmotInternal->coord_tp);
		SET_MOTION_ERROR_FLAG(1);
		break;
	    } else if (!limits_ok()) {
		reportError(_("can't do linear move with limits exceeded"));
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		tpAbort(&emcmotInternal->coord_tp);
		SET_MOTION_ERROR_FLAG(1);
		break;
	    }

		if(emcmotStatus->atspeed_next_feed && is_feed_type(emcmotCommand->motion_type) ) {
			issue_atspeed = 1;
			emcmotStatus->atspeed_next_feed = 0;
		}
		if(!is_feed_type(emcmotCommand->motion_type) &&
				emcmotStatus->spindle_status[emcmotCommand->spindle].css_factor) {
			emcmotStatus->atspeed_next_feed = 1;
		}

	    /* append it to the emcmotInternal->coord_tp */
	    tpSetId(&emcmotInternal->coord_tp, emcmotCommand->id);
	    int res_addline = tpAddLine(&emcmotInternal->coord_tp,
					emcmotCommand->pos,
					emcmotCommand->motion_type,
					emcmotCommand->vel,
					emcmotCommand->ini_maxvel,
					emcmotCommand->acc,
					emcmotCommand->ini_maxjerk,
                                        emcmotCommand->vlimit_scale,
                                        emcmotCommand->warp,
                                        emcmotCommand->steer,
					emcmotStatus->enables_new,
					issue_atspeed,
					emcmotCommand->turn,
					emcmotCommand->tag);
        //KLUDGE ignore zero length line
        if (res_addline < 0) {
            reportError(_("can't add linear move at line %d, error code %d"),
                    emcmotCommand->id, res_addline);
            emcmotStatus->commandStatus = EMCMOT_COMMAND_BAD_EXEC;
            tpAbort(&emcmotInternal->coord_tp);
            SET_MOTION_ERROR_FLAG(1);
            break;
        } else if (res_addline != 0) {
            //TODO make this hand-shake more explicit
            //KLUDGE Non fatal error, need to restore state so that the next
            //line properly handles at_speed
            if (issue_atspeed) {
                emcmotStatus->atspeed_next_feed = 1;
            }
        } else {
		SET_MOTION_ERROR_FLAG(0);
		/* set flag that indicates all joints need rehoming, if any
		   joint is moved in joint mode, for machines with no forward
		   kins */
		rehomeAll = 1;
	    }
	    break;

	case EMCMOT_SET_JOINT_LINE: {
	    /* a move interpolated in joint space to a Cartesian endpoint: the
	       inverse runs once here, at the endpoint, and the planner takes
	       the joints from there; or the endpoint is given as joints and
	       the forward says where that is.  Or a line on another
	       kinematics type to the joints given, which the servo thread
	       follows with that type's inverse */
	    double start[EMCMOT_MAX_JOINTS], target[EMCMOT_MAX_JOINTS];
	    EmcPose end = emcmotCommand->pos;
	    EmcPose path_start, path_end;
	    double length = 0.0, vmax = 0.0, amax = 0.0, jmax = 0.0;
	    const int path = emcmotCommand->path_type;
	    int bad = 0, axis_num;

	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_JOINT_LINE");
	    if (!GET_MOTION_COORD_FLAG() || !GET_MOTION_ENABLE_FLAG()) {
		reportError(_("need to be enabled, in coord mode for joint interpolated move"));
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_COMMAND;
		SET_MOTION_ERROR_FLAG(1);
		break;
	    }
	    if (!limits_ok()) {
		reportError(_("can't do joint interpolated move with limits exceeded"));
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		tpAbort(&emcmotInternal->coord_tp);
		SET_MOTION_ERROR_FLAG(1);
		break;
	    }
	    /* an external offset is applied to the world position on the way
	       to the inverse every cycle, which a joint interpolated segment
	       does not go through */
	    for (axis_num = 0; axis_num < EMCMOT_MAX_AXIS; axis_num++) {
		if (axis_get_ext_offset_curr_pos(axis_num) != 0.0) { bad = 1; }
	    }
	    if (bad) {
		reportError(_("can't do joint interpolated move on line %d with an external offset applied"),
			    emcmotCommand->id);
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		tpAbort(&emcmotInternal->coord_tp);
		SET_MOTION_ERROR_FLAG(1);
		break;
	    }

	    /* where the queue ends in joint space */
	    if (!queue_end_joints(start)) {
		EmcPose goal;
		tpGetGoalPos(&emcmotInternal->coord_tp, &goal);
		if (inverse_settled(&goal, start, &iflags, &fflags) != 0) {
		    reportError(_("joint interpolated move on line %d: the queue end fails kinematicsInverse"),
				emcmotCommand->id);
		    emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		    tpAbort(&emcmotInternal->coord_tp);
		    SET_MOTION_ERROR_FLAG(1);
		    break;
		}
	    }

	    for (joint_num = 0; joint_num < EMCMOT_MAX_JOINTS; joint_num++) { target[joint_num] = start[joint_num]; }
	    if (path >= 0 && !emcmotCommand->have_joint_target) {
		reportError(_("the move on line %d along kinematics type %d names no joints to end on"),
			    emcmotCommand->id, path);
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		tpAbort(&emcmotInternal->coord_tp);
		SET_MOTION_ERROR_FLAG(1);
		break;
	    }
	    if (emcmotCommand->have_joint_target) {
		for (joint_num = 0; joint_num < NO_OF_KINS_JOINTS; joint_num++) {
		    target[joint_num] = emcmotCommand->joint_target[joint_num];
		}
		if (kinematicsForward(target, &end, &fflags, &iflags) != 0) {
		    reportError(_("joint interpolated move on line %d fails kinematicsForward"),
				emcmotCommand->id);
		    emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		    tpAbort(&emcmotInternal->coord_tp);
		    SET_MOTION_ERROR_FLAG(1);
		    break;
		}
		/* the joints were solved for the pose sent: the move ends on
		   it, not on the forward's rounding of it, or a rotary move
		   after it under TCP would carry that rounding as its length */
		if (poses_within(&end, &emcmotCommand->pos, JOINT_POSE_SNAP)) { end = emcmotCommand->pos; }
		/* the joints named still have to keep the machine frame in the box */
		if (!box_ok(target, &end, emcmotCommand->id, "Joint interpolated")) {
		    reportError(_("invalid params in joint interpolated move"));
		    emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		    tpAbort(&emcmotInternal->coord_tp);
		    SET_MOTION_ERROR_FLAG(1);
		    break;
		}
	    } else {
		if (!inRange(end, emcmotCommand->id, "Joint interpolated")) {
		    reportError(_("invalid params in joint interpolated move"));
		    emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		    tpAbort(&emcmotInternal->coord_tp);
		    SET_MOTION_ERROR_FLAG(1);
		    break;
		}
		if (inverse_settled(&end, target, &iflags, &fflags) != 0) {
		    reportError(_("joint interpolated move on line %d fails kinematicsInverse"),
				emcmotCommand->id);
		    emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		    tpAbort(&emcmotInternal->coord_tp);
		    SET_MOTION_ERROR_FLAG(1);
		    break;
		}
	    }

	    /* a line on another type runs between that type's poses of the
	       two joint sets: the ones the interpreter solved, if the joints
	       still give them */
	    if (path >= 0
		&& (path_end_pose(path, start, &emcmotCommand->path_start, &path_start) != 0
		    || path_end_pose(path, target, &emcmotCommand->path_end, &path_end) != 0
		    || !(emcmotCommand->path_length > 0.0))) {
		reportError(_("the move on line %d along kinematics type %d does not start or end"
			      " where the interpreter solved it"),
			    emcmotCommand->id, path);
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		tpAbort(&emcmotInternal->coord_tp);
		SET_MOTION_ERROR_FLAG(1);
		break;
	    }

	    /* a line on another type is as long as canon measured it, and a
	       joint has at least its own distance to go over that length */
	    if (joint_line_rates(start, target, emcmotCommand->id, path >= 0 ? emcmotCommand->path_length : 0.0,
				 &length, &vmax, &amax, &jmax) != 0) {
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		tpAbort(&emcmotInternal->coord_tp);
		SET_MOTION_ERROR_FLAG(1);
		break;
	    }

	    /* and canon's caps for the line, which sampled what the joints
	       do along it on that type */
	    if (path >= 0) {
		if (emcmotCommand->vel > 0.0 && emcmotCommand->vel < vmax) {
		    vmax = emcmotCommand->vel;
		}
		if (emcmotCommand->acc > 0.0 && emcmotCommand->acc < amax) {
		    amax = emcmotCommand->acc;
		}
	    }

	    /* a feed asks for a time; the joint limits still cap it */
	    double vreq = vmax;
	    if (emcmotCommand->joint_seconds > 0.0 && length / emcmotCommand->joint_seconds < vmax) {
		vreq = length / emcmotCommand->joint_seconds;
	    }
	    tpSetId(&emcmotInternal->coord_tp, emcmotCommand->id);
	    int res_addjoint = tpAddJointLine(&emcmotInternal->coord_tp,
					      start, target, NO_OF_KINS_JOINTS, end,
					      path, &path_start, &path_end, length,
					      emcmotCommand->motion_type,
					      vreq, vmax, amax, jmax,
					      emcmotCommand->joint_seconds,
					      emcmotStatus->enables_new,
					      emcmotCommand->tag);
	    if (res_addjoint < 0) {
		reportError(_("can't add joint interpolated move at line %d, error code %d"),
			    emcmotCommand->id, res_addjoint);
		emcmotStatus->commandStatus = EMCMOT_COMMAND_BAD_EXEC;
		tpAbort(&emcmotInternal->coord_tp);
		SET_MOTION_ERROR_FLAG(1);
		break;
	    } else if (res_addjoint == 0) {
		SET_MOTION_ERROR_FLAG(0);
		rehomeAll = 1;
	    }
	    break;
	}

	case EMCMOT_SET_CIRCLE:
	    /* emcmotInternal->coord_tp up a circular move */
	    /* requires coordinated mode, enable on, not on limits */
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_CIRCLE");
	    if (!GET_MOTION_COORD_FLAG() || !GET_MOTION_ENABLE_FLAG()) {
		reportError(_("need to be enabled, in coord mode for circular move"));
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_COMMAND;
		SET_MOTION_ERROR_FLAG(1);
		break;
	    } else if (!inRange(emcmotCommand->pos, emcmotCommand->id, "Circular")) {
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		tpAbort(&emcmotInternal->coord_tp);
		SET_MOTION_ERROR_FLAG(1);
		break;
	    } else if (!limits_ok()) {
		reportError(_("can't do circular move with limits exceeded"));
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		tpAbort(&emcmotInternal->coord_tp);
		SET_MOTION_ERROR_FLAG(1);
		break;
	    }
            if(emcmotStatus->atspeed_next_feed) {
                issue_atspeed = 1;
                emcmotStatus->atspeed_next_feed = 0;
            }
	    /* append it to the emcmotInternal->coord_tp */
	    tpSetId(&emcmotInternal->coord_tp, emcmotCommand->id);
	    int res_addcircle = tpAddCircle(&emcmotInternal->coord_tp, emcmotCommand->pos,
                            emcmotCommand->center, emcmotCommand->normal,
                            emcmotCommand->turn, emcmotCommand->motion_type,
                            emcmotCommand->vel, emcmotCommand->ini_maxvel,
                            emcmotCommand->acc, emcmotCommand->ini_maxjerk,
                            emcmotCommand->vlimit_scale, emcmotStatus->enables_new,
			    issue_atspeed, emcmotCommand->tag);
        if (res_addcircle < 0) {
            reportError(_("can't add circular move at line %d, error code %d"),
                    emcmotCommand->id, res_addcircle);
		emcmotStatus->commandStatus = EMCMOT_COMMAND_BAD_EXEC;
		tpAbort(&emcmotInternal->coord_tp);
		SET_MOTION_ERROR_FLAG(1);
		break;
        } else if (res_addcircle != 0) {
            //FIXME! This is a band-aid for a single issue, but there may be
            //other consequences of non-fatal errors from AddXXX functions. We
            //either need to fix the root cause (subtle position error after
            //homing), or have a full restore here.
            if (issue_atspeed) {
                emcmotStatus->atspeed_next_feed = 1;
            }
        } else {
		SET_MOTION_ERROR_FLAG(0);
		/* set flag that indicates all joints need rehoming, if any
		   joint is moved in joint mode, for machines with no forward
		   kins */
		rehomeAll = 1;
	    }
	    break;

	case EMCMOT_SET_VEL:
	    /* set the velocity for subsequent moves */
	    /* can do it at any time */
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_VEL");
	    emcmotStatus->vel = emcmotCommand->vel;
	    tpSetVmax(&emcmotInternal->coord_tp, emcmotStatus->vel, emcmotCommand->ini_maxvel);
	    break;

	case EMCMOT_SET_VEL_LIMIT:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_VEL_LIMIT");
	    emcmot_config_change();
	    /* set the absolute max velocity for all subsequent moves */
	    /* can do it at any time */
	    emcmotConfig->limitVel = emcmotCommand->vel;
	    tpSetVlimit(&emcmotInternal->coord_tp, emcmotConfig->limitVel);
	    break;

	case EMCMOT_SET_JOINT_VEL_LIMIT:
	    /* set joint max velocity */
	    /* can do it at any time */
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_JOINT_VEL_LIMIT %d", joint_num);
	    emcmot_config_change();
	    /* check joint range */
	    if (joint == 0) {
		break;
	    }
	    joint->vel_limit = emcmotCommand->vel;
	    break;

	case EMCMOT_SET_JOINT_ACC_LIMIT:
	    /* set joint max acceleration */
	    /* can do it at any time */
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_JOINT_ACC_LIMIT %d", joint_num);
	    emcmot_config_change();
	    /* check joint range */
	    if (joint == 0) {
		break;
	    }
	    joint->acc_limit = emcmotCommand->acc;
	    break;

	case EMCMOT_SET_JOINT_JERK_LIMIT:
		/* set joint max jerk */
		/* can do it at any time */
		rtapi_print_msg(RTAPI_MSG_DBG, "SET_JOINT_JERK_LIMIT j(%d) jerk(%f)", joint_num, emcmotCommand->jerk);
		emcmot_config_change();
		if (joint == 0) {
		break;
		}
		joint->jerk_limit = emcmotCommand->jerk;
		break;

	case EMCMOT_SET_ACC:
	    /* set the max acceleration */
	    /* can do it at any time */
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_ACCEL");
	    emcmotStatus->acc = emcmotCommand->acc;
	    tpSetAmax(&emcmotInternal->coord_tp, emcmotStatus->acc);
	    break;
 
	case EMCMOT_SET_JERK:
		/* set the traj jerk for jogging */
		/* can do it at any time */
		rtapi_print_msg(RTAPI_MSG_DBG, "SET_JERK, jerk(%f)", emcmotCommand->jerk);
		emcmotStatus->jerk = emcmotCommand->jerk;
		break;

	case EMCMOT_SET_PLANNER_TYPE:
		/* set the type of planner: 0 = trapezoidal, 1 = S-curve */
		/* ===== BEGIN PLANNER_SWITCH_DEFER (reversible) =====================
		 * Apply instantly ONLY when motion is idle. During motion, latch the
		 * request and let emcmotApplyPendingPlannerType() apply it at queue-idle
		 * (never aborts). A one-shot WARN tells the operator it is pending.
		 * ORIGINAL behaviour (applied immediately, "can do it at any time"):
		 *     if (emcmotCommand->planner_type != 0 && emcmotCommand->planner_type != 1)
		 *         emcmotStatus->planner_type = 0;
		 *     else
		 *         emcmotStatus->planner_type = emcmotCommand->planner_type;
		 */
		rtapi_print_msg(RTAPI_MSG_DBG, "SET_PLANNER_TYPE, type(%d)", emcmotCommand->planner_type);
		{
			/* Only 0 and 1 are supported; coerce anything else to 0. */
			int req = (emcmotCommand->planner_type == 1) ? 1 : 0;
			/* G64_R_PLANNER guard (parity with initraj/inihal, which force
			 * type 0 when jerk is unset): refuse an S-curve request when no
			 * valid TRAJ-level max jerk is configured, instead of entering a
			 * degraded per-segment-fallback state. */
			if (req == 1 && emcmotStatus->jerk < 1.0) {
				reportError(_("S-curve planner refused: no usable jerk limit - set [TRAJ]MAX_LINEAR_JERK and per-axis [AXIS_*]MAX_JERK"));
				break;
			}
			if (planner_switch_motion_idle()) {
				/* idle: instant switch, drop any stale pending request */
				emcmotStatus->planner_type = req;
				planner_type_switch_pending = 0;
			} else if (req != emcmotStatus->planner_type) {
				/* moving: defer until the queue drains (never abort) */
				planner_type_pending_value = req;
				if (!planner_type_switch_pending) {
					planner_type_switch_pending = 1;
					/* operator-facing: reportError() surfaces in the GUI (unlike
					 * rtapi_print_msg, which only hits the RTAPI log/terminal). */
					reportError(_("planner switch deferred until queued motion completes (requested type %d)"), req);
				}
			} else {
				/* request already equals current type: cancel any pending switch */
				planner_type_switch_pending = 0;
			}
		}
		/* ===== END PLANNER_SWITCH_DEFER ==================================== */
		break;

	case EMCMOT_SET_SCURVE_PEAK_SCALE:
		/* S-curve rest-to-rest peak velocity scale: 0.5 = faithful (original
		 * behaviour), 1.0 = physically-correct (full jerk-feasible cornering).
		 * Runtime-tunable; clamp to a sane range. */
		rtapi_print_msg(RTAPI_MSG_DBG, "SET_SCURVE_PEAK_SCALE, scale(%f)", emcmotCommand->scurve_peak_scale);
		if (emcmotCommand->scurve_peak_scale < 0.1) {
			emcmotStatus->scurve_peak_scale = 0.1;
		} else if (emcmotCommand->scurve_peak_scale > 1.0) {
			emcmotStatus->scurve_peak_scale = 1.0;
		} else {
			emcmotStatus->scurve_peak_scale = emcmotCommand->scurve_peak_scale;
		}
		break;

	case EMCMOT_PAUSE:
	    /* pause the motion */
	    /* can happen at any time */
	    rtapi_print_msg(RTAPI_MSG_DBG, "PAUSE");
	    tpPause(&emcmotInternal->coord_tp);
	    emcmotStatus->paused = 1;
	    break;

	case EMCMOT_REVERSE:
	    /* run motion in reverse*/
	    /* only allowed during a pause */
	    rtapi_print_msg(RTAPI_MSG_DBG, "REVERSE");
	    tpSetRunDir(&emcmotInternal->coord_tp, TC_DIR_REVERSE);
	    break;

	case EMCMOT_FORWARD:
	    /* run motion in reverse*/
	    /* only allowed during a pause */
	    rtapi_print_msg(RTAPI_MSG_DBG, "FORWARD");
	    tpSetRunDir(&emcmotInternal->coord_tp, TC_DIR_FORWARD);
	    break;

	case EMCMOT_RESUME:
	    /* resume paused motion */
	    /* can happen at any time */
	    rtapi_print_msg(RTAPI_MSG_DBG, "RESUME");
	    emcmotStatus->stepping = 0;
	    tpResume(&emcmotInternal->coord_tp);
	    emcmotStatus->paused = 0;
	    break;

	case EMCMOT_STEP:
	    /* resume paused motion until id changes */
	    /* can happen at any time */
            rtapi_print_msg(RTAPI_MSG_DBG, "STEP");
            if(emcmotStatus->paused) {
                emcmotInternal->idForStep = emcmotStatus->id;
                emcmotStatus->stepping = 1;
                tpResume(&emcmotInternal->coord_tp);
                emcmotStatus->paused = 1;
            } else {
		reportError(_("MOTION: can't STEP while already executing"));
	    }
	    break;

	case EMCMOT_FEED_SCALE:
	    /* override speed */
	    /* can happen at any time */
	    rtapi_print_msg(RTAPI_MSG_DBG, "FEED SCALE");
	    if (emcmotCommand->scale < 0.0) {
		emcmotCommand->scale = 0.0;	/* clamp it */
	    }
	    emcmotStatus->feed_scale = emcmotCommand->scale;
	    break;

	case EMCMOT_RAPID_SCALE:
	    /* override rapids */
	    /* can happen at any time */
	    rtapi_print_msg(RTAPI_MSG_DBG, "RAPID SCALE");
	    if (emcmotCommand->scale < 0.0) {
		emcmotCommand->scale = 0.0;	/* clamp it */
	    }
	    emcmotStatus->rapid_scale = emcmotCommand->scale;
	    break;

	case EMCMOT_FS_ENABLE:
	    /* enable/disable overriding speed */
	    /* can happen at any time */
	    if ( emcmotCommand->mode != 0 ) {
		rtapi_print_msg(RTAPI_MSG_DBG, "FEED SCALE: ON");
		emcmotStatus->enables_new |= FS_ENABLED;
            } else {
		rtapi_print_msg(RTAPI_MSG_DBG, "FEED SCALE: OFF");
		emcmotStatus->enables_new &= ~FS_ENABLED;
	    }
	    break;

	case EMCMOT_FH_ENABLE:
	    /* enable/disable feed hold */
	    /* can happen at any time */
	    if ( emcmotCommand->mode != 0 ) {
		rtapi_print_msg(RTAPI_MSG_DBG, "FEED HOLD: ENABLED");
		emcmotStatus->enables_new |= FH_ENABLED;
            } else {
		rtapi_print_msg(RTAPI_MSG_DBG, "FEED HOLD: DISABLED");
		emcmotStatus->enables_new &= ~FH_ENABLED;
	    }
	    break;

	case EMCMOT_SPINDLE_SCALE:
	    /* override spindle speed */
	    /* can happen at any time */
	    rtapi_print_msg(RTAPI_MSG_DBG, "SPINDLE SCALE");
	    if (emcmotCommand->scale < 0.0) {
		emcmotCommand->scale = 0.0;	/* clamp it */
	    }
	    emcmotStatus->spindle_status[emcmotCommand->spindle].scale = emcmotCommand->scale;
	    break;

	case EMCMOT_SS_ENABLE:
	    /* enable/disable/lock overriding spindle speed */
	    /* can happen at any time */
	    switch ( emcmotCommand->mode ) {
	    case EMC_SO_OVERRIDE_LOCK:
		/* hold whatever is in effect when the first locked move starts */
		rtapi_print_msg(RTAPI_MSG_DBG, "SPINDLE SCALE: LOCK");
		emcmotStatus->enables_new |= SS_LOCKED;
		break;
	    case EMC_SO_OVERRIDE_OFF:
		rtapi_print_msg(RTAPI_MSG_DBG, "SPINDLE SCALE: OFF");
		emcmotStatus->enables_new &= ~(SS_ENABLED | SS_LOCKED);
		break;
	    default:
		rtapi_print_msg(RTAPI_MSG_DBG, "SPINDLE SCALE: ON");
		emcmotStatus->enables_new |= SS_ENABLED;
		emcmotStatus->enables_new &= ~SS_LOCKED;
		break;
	    }
	    break;

	case EMCMOT_AF_ENABLE:
	    /* enable/disable adaptive feedrate override from HAL pin */
	    /* can happen at any time */
	    if ( emcmotCommand->flags != 0 ) {
		rtapi_print_msg(RTAPI_MSG_DBG, "ADAPTIVE FEED: ON");
		emcmotStatus->enables_new |= AF_ENABLED;
            } else {
		rtapi_print_msg(RTAPI_MSG_DBG, "ADAPTIVE FEED: OFF");
		emcmotStatus->enables_new &= ~AF_ENABLED;
	    }
	    break;

	case EMCMOT_DISABLE:
	    /* go into disable */
	    /* can happen at any time */
	    /* reset the emcmotInternal->enabling flag to defer disable until
	       controller cycle (it *will* be honored) */
	    rtapi_print_msg(RTAPI_MSG_DBG, "DISABLE");
	    emcmotInternal->enabling = 0;
	    if (emcmotConfig->kinType == KINEMATICS_INVERSE_ONLY) {
		emcmotInternal->teleoperating = 0;
		emcmotInternal->coordinating = 0;
	    }
	    break;

	case EMCMOT_ENABLE:
	    /* come out of disable */
	    /* can happen at any time */
	    /* set the emcmotInternal->enabling flag to defer enable until
	       controller cycle */
	    rtapi_print_msg(RTAPI_MSG_DBG, "ENABLE");
	    if ( !hal_get_bool(emcmot_hal_data->enable) ) {
		reportError(_("can't enable motion, enable input is false"));
	    } else {
		emcmotInternal->enabling = 1;
		if (emcmotConfig->kinType == KINEMATICS_INVERSE_ONLY) {
		    emcmotInternal->teleoperating = 0;
		    emcmotInternal->coordinating = 0;
		}
	    }
	    break;

	case EMCMOT_JOINT_ACTIVATE:
	    /* make joint active, so that amps will be enabled when system is
	       enabled or disabled */
	    /* can be done at any time */
	    rtapi_print_msg(RTAPI_MSG_DBG, "JOINT_ACTIVATE %d", joint_num);
	    if (joint == 0) {
		break;
	    }
	    SET_JOINT_ACTIVE_FLAG(joint, 1);
	    break;

	case EMCMOT_JOINT_DEACTIVATE:
	    /* make joint inactive, so that amps won't be affected when system
	       is enabled or disabled */
	    /* can be done at any time */
	    rtapi_print_msg(RTAPI_MSG_DBG, "JOINT_DEACTIVATE %d", joint_num);
	    if (joint == 0) {
		break;
	    }
	    SET_JOINT_ACTIVE_FLAG(joint, 0);
	    break;

	case EMCMOT_JOINT_HOME:
	    /* home the specified joint */
	    /* need to be in free mode, enable on */
	    /* this just sets the initial state, then the state machine in
	       homing.c does the rest */
	    rtapi_print_msg(RTAPI_MSG_DBG, "JOINT_HOME %d", joint_num);

	    /* Normally homing requires free (joint) mode. The queued G28.2 path
	     * (emctaskmain EMC_TASK_EXEC::WAITING_FOR_HOMING) dips motion into
	     * FREE before issuing this command; while that transition is still
	     * settling motion_state can read non-FREE for a cycle. Accept the
	     * command in exactly that window -- in position, nothing queued, and
	     * a FREE transition already pending (teleop and coord both cleared)
	     * -- so a G-code-triggered home from MDI / a program is honored.
	     *
	     * Do NOT accept it merely because motion is idle: an immediate home
	     * (halui, linuxcncrsh, c.home(n)) on an already-homed machine sitting
	     * in TELEOP is idle too, and do_homing() only advances in FREE
	     * (control.c), so accepting it there would silently drop the
	     * request (found in review of PR #4172). */
	    if (emcmotStatus->motion_state != EMCMOT_MOTION_FREE
		&& !(GET_MOTION_INPOS_FLAG() && emcmotStatus->depth == 0
		     && !emcmotInternal->teleoperating
		     && !emcmotInternal->coordinating)) {
		reportError(_("must be in joint mode to home"));
		return;
	    }
	    if (hal_get_bool(emcmot_hal_data->homing_inhibit)) {
	        reportError(_("Homing denied by motion.homing-inhibit joint=%d\n"),
	                   joint_num);
                return;
	    }
	    if ( get_homing_is_active() ) {
	        reportError("Homing not possible until current homing process is finished.\n");
	        return;
	    }
	    if (!GET_MOTION_ENABLE_FLAG()) {
		break;
	    }

	    // Negative joint_num specifies homeall
	    do_home_joint(joint_num);
	    break;

	case EMCMOT_JOINT_UNHOME:
            /* unhome the specified joint, or all joints if -1, or volatile joints if -2 */
            rtapi_print_msg(RTAPI_MSG_DBG, "JOINT_UNHOME %d", joint_num);

            if (   (emcmotStatus->motion_state != EMCMOT_MOTION_FREE)
                && (emcmotStatus->motion_state != EMCMOT_MOTION_DISABLED)) {
                reportError(_("must be in joint mode or disabled to unhome"));
                return;
            }

            // For configs that require homing and have joints configured as VOLATILE_HOME
            // 'get_allhomed()' will change from TRUE to FALSE. If that happens we need to
            // switch motion mode to 'free'.
            if ( get_allhomed() && (joint_num == -2) ) {
                set_unhomed(joint_num,emcmotStatus->motion_state);
                if (!get_allhomed()) {
                    emcmotInternal->teleoperating = 0;
                    SET_MOTION_TELEOP_FLAG(0);
                    emcmotInternal->coordinating = 0;
                    SET_MOTION_COORD_FLAG(0);
                }
            }
            else {
                set_unhomed(joint_num,emcmotStatus->motion_state);
            }

            break;

	case EMCMOT_CLEAR_PROBE_FLAGS:
	    rtapi_print_msg(RTAPI_MSG_DBG, "CLEAR_PROBE_FLAGS");
	    emcmotStatus->probing = 0;
            emcmotStatus->probeTripped = 0;
	    break;

	case EMCMOT_PROBE:
	    /* most of this is taken from EMCMOT_SET_LINE */
	    /* emcmotInternal->coord_tp up a linear move */
	    /* requires coordinated mode, enable off, not on limits */
	    rtapi_print_msg(RTAPI_MSG_DBG, "PROBE");
	    if (!GET_MOTION_COORD_FLAG() || !GET_MOTION_ENABLE_FLAG()) {
		reportError(_("need to be enabled, in coord mode for probe move"));
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_COMMAND;
		SET_MOTION_ERROR_FLAG(1);
		break;
	    } else if (!inRange(emcmotCommand->pos, emcmotCommand->id, "Probe")) {
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		tpAbort(&emcmotInternal->coord_tp);
		SET_MOTION_ERROR_FLAG(1);
		break;
	    } else if (!limits_ok()) {
		reportError(_("can't do probe move with limits exceeded"));
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		tpAbort(&emcmotInternal->coord_tp);
		SET_MOTION_ERROR_FLAG(1);
		break;
	    } else if (!(emcmotCommand->probe_type & 1)) {
                // if suppress errors = off...

                int probeval = hal_get_bool(emcmot_hal_data->probe_input);
                int probe_whenclears = !!(emcmotCommand->probe_type & 2);

                if (probeval != probe_whenclears) {
                    // the probe is already in the state we're seeking.
                    if(probe_whenclears)
                        reportError(_("Probe is already clear when starting G38.4 move"));
                    else
                        reportError(_("Probe is already tripped when starting G38.2 move"));

                    emcmotStatus->commandStatus = EMCMOT_COMMAND_BAD_EXEC;
                    tpAbort(&emcmotInternal->coord_tp);
                    SET_MOTION_ERROR_FLAG(1);
                    break;
                }
            }

	    /* A probe is a feed-type move, so honor any pending at-speed
	       barrier just like G1: wait for spindle.N.at-speed (spin-up after
	       M3, or stop after M5) before the probe starts. */
	    if (emcmotStatus->atspeed_next_feed) {
		issue_atspeed = 1;
		emcmotStatus->atspeed_next_feed = 0;
	    }

	    /* append it to the emcmotInternal->coord_tp */
	    tpSetId(&emcmotInternal->coord_tp, emcmotCommand->id);
	    if (-1 == tpAddLine(&emcmotInternal->coord_tp,
				emcmotCommand->pos,
				emcmotCommand->motion_type,
				emcmotCommand->vel,
				emcmotCommand->ini_maxvel,
				emcmotCommand->acc,
				emcmotCommand->ini_maxjerk,
                                emcmotCommand->vlimit_scale,
                                NULL,
                                NULL,
				emcmotStatus->enables_new,
				issue_atspeed,
				-1,
				emcmotCommand->tag)) {
		reportError(_("can't add probe move"));
		emcmotStatus->commandStatus = EMCMOT_COMMAND_BAD_EXEC;
		tpAbort(&emcmotInternal->coord_tp);
		SET_MOTION_ERROR_FLAG(1);
		break;
	    } else {
		emcmotStatus->probing = 1;
                emcmotStatus->probe_type = emcmotCommand->probe_type;
		SET_MOTION_ERROR_FLAG(0);
		/* set flag that indicates all joints need rehoming, if any
		   joint is moved in joint mode, for machines with no forward
		   kins */
		rehomeAll = 1;
	    }
	    break;

	case EMCMOT_RIGID_TAP:
	    /* most of this is taken from EMCMOT_SET_LINE */
	    /* emcmotInternal->coord_tp up a linear move */
	    /* requires coordinated mode, enable off, not on limits */
	    rtapi_print_msg(RTAPI_MSG_DBG, "RIGID_TAP");
	    if (!GET_MOTION_COORD_FLAG() || !GET_MOTION_ENABLE_FLAG()) {
		reportError(_("need to be enabled, in coord mode for rigid tap move"));
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_COMMAND;
		SET_MOTION_ERROR_FLAG(1);
		break;
	    } else if (!inRange(emcmotCommand->pos, emcmotCommand->id, "Rigid tap")) {
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		tpAbort(&emcmotInternal->coord_tp);
		SET_MOTION_ERROR_FLAG(1);
		break;
	    } else if (!limits_ok()) {
		reportError(_("can't do rigid tap move with limits exceeded"));
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		tpAbort(&emcmotInternal->coord_tp);
		SET_MOTION_ERROR_FLAG(1);
		break;
	    }

	    /* append it to the emcmotInternal->tp */
	    tpSetId(&emcmotInternal->coord_tp, emcmotCommand->id);
        int res_addtap = tpAddRigidTap(&emcmotInternal->coord_tp,
                                    emcmotCommand->pos,
                                    emcmotCommand->vel,
                                    emcmotCommand->ini_maxvel,
                                    emcmotCommand->acc,
									emcmotCommand->ini_maxjerk,
                                    emcmotStatus->enables_new,
                                    emcmotCommand->scale,
                                    emcmotCommand->tag);
        if (res_addtap < 0) {
            emcmotStatus->atspeed_next_feed = 0; /* rigid tap always waits for spindle to be at-speed */
            reportError(_("can't add rigid tap move at line %d, error code %d"),
                    emcmotCommand->id, res_addtap);
		tpAbort(&emcmotInternal->coord_tp);
		SET_MOTION_ERROR_FLAG(1);
		break;
	    } else {
		SET_MOTION_ERROR_FLAG(0);
	    }
	    break;

	case EMCMOT_SET_DEBUG:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_DEBUG");
	    emcmotConfig->debug = emcmotCommand->debug;
	    emcmot_config_change();
	    break;

	/* needed for synchronous I/O */
	case EMCMOT_SET_AOUT:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_AOUT");
	    if (emcmotCommand->out >= emcmotConfig->numAIO) {
		reportError(_("M67/M68 E%d: no such analog output (num_aio=%d)"),
			    emcmotCommand->out, emcmotConfig->numAIO);
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		break;
	    }
	    if (emcmotCommand->now) { //we set it right away
		emcmotAioWrite(emcmotCommand->out, emcmotCommand->minLimit);
	    } else { // we put it on the TP queue, warning: only room for one in there, any new ones will overwrite
		tpSetAout(&emcmotInternal->coord_tp, emcmotCommand->out,
		    emcmotCommand->minLimit, emcmotCommand->maxLimit);
	    }
	    break;

	case EMCMOT_SET_DOUT:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_DOUT");
	    if (emcmotCommand->out >= emcmotConfig->numDIO) {
		/* refuse the command, so task stops the program instead of
		   running on with an output that never switches */
		reportError(_("M62-M65 P%d: no such digital output (num_dio=%d)"),
			    emcmotCommand->out, emcmotConfig->numDIO);
		emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_PARAMS;
		break;
	    }
	    if (emcmotCommand->now) { //we set it right away
		emcmotDioWrite(emcmotCommand->out, emcmotCommand->start);
	    } else { // we put it on the TP queue, warning: only room for one in there, any new ones will overwrite
		tpSetDout(&emcmotInternal->coord_tp, emcmotCommand->out,
		    emcmotCommand->start, emcmotCommand->end);
	    }
	    break;

    case EMCMOT_SET_SPINDLE_PARAMS:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SPINDLE_SETUP: spindle %d/%d max_pos %f min_pos %f"
                "max_neg %f min_neg %f, home: %f, %f, %d",
                        emcmotCommand->spindle, emcmotConfig->numSpindles, emcmotCommand->maxLimit,
                        emcmotCommand->min_pos_speed, emcmotCommand->max_neg_speed, emcmotCommand->minLimit,
                        emcmotCommand->search_vel, emcmotCommand->home, emcmotCommand->home_sequence);
	    spindle_num = emcmotCommand->spindle;
        if (spindle_num >= emcmotConfig->numSpindles){
            reportError(_("Attempt to configure non-existent spindle"));
            emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_COMMAND;
            break;
        }
        emcmotStatus->spindle_status[spindle_num].max_pos_speed = emcmotCommand->maxLimit;
        emcmotStatus->spindle_status[spindle_num].min_neg_speed = emcmotCommand->minLimit;
        emcmotStatus->spindle_status[spindle_num].max_neg_speed = emcmotCommand->max_neg_speed;
        emcmotStatus->spindle_status[spindle_num].min_pos_speed = emcmotCommand->min_pos_speed;
        emcmotStatus->spindle_status[spindle_num].home_search_vel = emcmotCommand->search_vel;
        emcmotStatus->spindle_status[spindle_num].home_sequence = emcmotCommand->home_sequence;
        emcmotStatus->spindle_status[spindle_num].increment = emcmotCommand->offset;

        break;
	case EMCMOT_SPINDLE_ON:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SPINDLE_ON: spindle %d/%d speed %d\n",
                        emcmotCommand->spindle, emcmotConfig->numSpindles, (int) emcmotCommand->vel);
	    spindle_num = emcmotCommand->spindle;
        if (spindle_num >= emcmotConfig->numSpindles){
            reportError(_("Attempt to start non-existent spindle"));
            emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_COMMAND;
            break;
        }
        s0 = spindle_num;
        s1 = spindle_num;
        if (spindle_num ==-1){
            s0 = 0;
            s1 = motion_num_spindles - 1;
        }
        for (n = s0; n<=s1; n++){

	        if (hal_get_bool(emcmot_hal_data->spindle[n].spindle_orient))
	    	rtapi_print_msg(RTAPI_MSG_DBG, "SPINDLE_ORIENT cancelled by SPINDLE_ON\n");
	        if (hal_get_bool(emcmot_hal_data->spindle[n].spindle_locked))
		    rtapi_print_msg(RTAPI_MSG_DBG, "spindle-locked cleared by SPINDLE_ON\n");
	        hal_set_bool(emcmot_hal_data->spindle[n].spindle_locked, 0);
	        hal_set_bool(emcmot_hal_data->spindle[n].spindle_orient, 0);
	        emcmotStatus->spindle_status[n].orient_state = EMCMOT_ORIENT_NONE;

	        /* if (emcmotStatus->spindle.orient) { */
	        /* 	reportError(_("can\'t turn on spindle during orient in progress")); */
	        /* 	emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_COMMAND; */
	        /* 	tpAbort(&emcmotInternal->tp); */
	        /* 	SET_MOTION_ERROR_FLAG(1); */
	        /* } else {...} */
	        rtapi_print_msg(RTAPI_MSG_DBG, "command state %d\n", emcmotCommand->state);
	        emcmotStatus->spindle_status[n].state = emcmotCommand->state;
	        emcmotStatus->spindle_status[n].speed = emcmotCommand->vel;
	        emcmotStatus->spindle_status[n].css_factor = emcmotCommand->ini_maxvel;
	        emcmotStatus->spindle_status[n].xoffset = emcmotCommand->acc;
            if (emcmotCommand->state) {
	            if (emcmotCommand->vel >= 0) {
		        emcmotStatus->spindle_status[n].direction = 1;
	            } else {
		        emcmotStatus->spindle_status[n].direction = -1;
	            }
	            emcmotStatus->spindle_status[n].brake = 0; //disengage brake
            }
            apply_spindle_limits(&emcmotStatus->spindle_status[n]);
        }
        emcmotStatus->atspeed_next_feed = emcmotCommand->wait_for_spindle_at_speed;

       // check whether it's passed correctly
       if (!emcmotStatus->atspeed_next_feed){
           rtapi_print_msg(RTAPI_MSG_DBG, "SPINDLE_ON without wait-for-atspeed");
       }
	   break;

	case EMCMOT_SPINDLE_OFF:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SPINDLE_OFF");
	    spindle_num = emcmotCommand->spindle;
        if (spindle_num >= emcmotConfig->numSpindles){
            reportError(_("Attempt to stop non-existent spindle <%d>"),spindle_num);
            emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_COMMAND;
            break;
        }
        s0 = spindle_num;
        s1 = spindle_num;
        if (spindle_num ==-1){
            s0 = 0;
            s1 = motion_num_spindles - 1;
        }
        for (n = s0; n<=s1; n++){

	        emcmotStatus->spindle_status[n].state = 0;
	        emcmotStatus->spindle_status[n].speed = 0;
	        emcmotStatus->spindle_status[n].direction = 0;
	        emcmotStatus->spindle_status[n].brake = 1; // engage brake
	        if (hal_get_bool(emcmot_hal_data->spindle[n].spindle_orient))
		    rtapi_print_msg(RTAPI_MSG_DBG, "SPINDLE_ORIENT cancelled by SPINDLE_OFF");
	        if (hal_get_bool(emcmot_hal_data->spindle[n].spindle_locked)){
		    rtapi_print_msg(RTAPI_MSG_DBG, "spindle-locked cleared by SPINDLE_OFF");
	            hal_set_bool(emcmot_hal_data->spindle[n].spindle_locked, 0);
            }
	        hal_set_bool(emcmot_hal_data->spindle[n].spindle_orient, 0);
	        emcmotStatus->spindle_status[n].orient_state = EMCMOT_ORIENT_NONE;
        }
        /* Optionally make the spindle stop an at-speed barrier: the next feed
           move waits until at-speed reflects the stopped state. Safe when
           unwired since at-speed defaults to 1 (see motion.c). */
        emcmotStatus->atspeed_next_feed = emcmotCommand->wait_for_spindle_at_speed;
	    break;

	case EMCMOT_SPINDLE_ORIENT:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SPINDLE_ORIENT");
	    spindle_num = emcmotCommand->spindle;
        if (spindle_num >= emcmotConfig->numSpindles){
            reportError(_("Attempt to orient non-existent spindle <%d>"),spindle_num);
            emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_COMMAND;
            break;
        }
        s0 = spindle_num;
        s1 = spindle_num;
        if (spindle_num ==-1){
            s0 = 0;
            s1 = motion_num_spindles - 1;
        }
        for (n = s0; n<=s1; n++){

	        if (n > emcmotConfig->numSpindles){
                rtapi_print_msg(RTAPI_MSG_ERR, "spindle number <%d> too high in M19",n);
                break;
	        }
	        if (hal_get_bool(emcmot_hal_data->spindle[n].spindle_orient)) {
		    rtapi_print_msg(RTAPI_MSG_DBG, "orient already in progress");

		    // mah:FIXME unsure whether this is ok or an error
		    /* reportError(_("orient already in progress")); */
		    /* emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_COMMAND; */
		    /* tpAbort(&emcmotInternal->tp); */
		    /* SET_MOTION_ERROR_FLAG(1); */
	        }
	        emcmotStatus->spindle_status[n].orient_state = EMCMOT_ORIENT_IN_PROGRESS;
	        emcmotStatus->spindle_status[n].speed = 0;
	        emcmotStatus->spindle_status[n].direction = 0;
	        // so far like spindle stop, except opening brake
	        emcmotStatus->spindle_status[n].brake = 0; // open brake

            // https://github.com/LinuxCNC/linuxcnc/issues/3389
            emcmotStatus->spindle_status[n].state = 0;
            hal_set_bool(emcmot_hal_data->spindle[n].spindle_on, 0);
            // https://github.com/LinuxCNC/linuxcnc/issues/3389

	        hal_set_real(emcmot_hal_data->spindle[n].spindle_orient_angle, emcmotCommand->orientation);
	        hal_set_sint(emcmot_hal_data->spindle[n].spindle_orient_mode, emcmotCommand->mode);
	        hal_set_bool(emcmot_hal_data->spindle[n].spindle_locked, 0);
	        hal_set_bool(emcmot_hal_data->spindle[n].spindle_orient, 1);

	        // mirror in spindle status
	        emcmotStatus->spindle_status[n].orient_fault = 0; // this pin read during spindle-orient == 1
	        emcmotStatus->spindle_status[n].locked = 0;
        }
	    break;

	case EMCMOT_SPINDLE_INCREASE:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SPINDLE_INCREASE");
	    spindle_num = emcmotCommand->spindle;
        if (spindle_num >= emcmotConfig->numSpindles){
            reportError(_("Attempt to increase non-existent spindle <%d>"),spindle_num);
            emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_COMMAND;
            break;
        }
        s0 = spindle_num;
        s1 = spindle_num;
        if (spindle_num ==-1){
            s0 = 0;
            s1 = motion_num_spindles - 1;
        }
        for (n = s0; n<=s1; n++){
	        if (emcmotStatus->spindle_status[n].speed > 0) {
		    emcmotStatus->spindle_status[n].speed += emcmotStatus->spindle_status[n].increment;
	        } else if (emcmotStatus->spindle_status[n].speed < 0) {
		    emcmotStatus->spindle_status[n].speed -= emcmotStatus->spindle_status[n].increment;
	        }
            apply_spindle_limits(&emcmotStatus->spindle_status[n]);
        }
	    break;

	case EMCMOT_SPINDLE_DECREASE:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SPINDLE_DECREASE");
	    spindle_num = emcmotCommand->spindle;
        if (spindle_num >= emcmotConfig->numSpindles){
            reportError(_("Attempt to decrease non-existent spindle <%d>."),spindle_num);
            emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_COMMAND;
            break;
        }
        s0 = spindle_num;
        s1 = spindle_num;
        if (spindle_num ==-1){
            s0 = 0;
            s1 = motion_num_spindles - 1;
        }
        for (n = s0; n<=s1; n++){
            if (emcmotStatus->spindle_status[n].speed > emcmotStatus->spindle_status[n].increment) {
                emcmotStatus->spindle_status[n].speed -= emcmotStatus->spindle_status[n].increment;
            } else if (emcmotStatus->spindle_status[n].speed < -1.0 * emcmotStatus->spindle_status[n].increment) {
                emcmotStatus->spindle_status[n].speed += emcmotStatus->spindle_status[n].increment;
            }
            apply_spindle_limits(&emcmotStatus->spindle_status[n]);
        }
        break;

	case EMCMOT_SPINDLE_BRAKE_ENGAGE:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SPINDLE_BRAKE_ENGAGE");
	    spindle_num = emcmotCommand->spindle;
        if (spindle_num >= emcmotConfig->numSpindles){
            reportError(_("Attempt to engage brake of non-existent spindle <%d>"),spindle_num);
            emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_COMMAND;
            break;
        }
        s0 = spindle_num;
        s1 = spindle_num;
        if (spindle_num ==-1){
            s0 = 0;
            s1 = motion_num_spindles - 1;
        }
        for (n = s0; n<=s1; n++){

	        emcmotStatus->spindle_status[n].speed = 0;
	        emcmotStatus->spindle_status[n].direction = 0;
	        emcmotStatus->spindle_status[n].brake = 1;
        }
	    break;

	case EMCMOT_SPINDLE_BRAKE_RELEASE:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SPINDLE_BRAKE_RELEASE");
	    spindle_num = emcmotCommand->spindle;
        if (spindle_num >= emcmotConfig->numSpindles){
            reportError(_("Attempt to release brake of non-existent spindle <%d>"),spindle_num);
            emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_COMMAND;
            break;
        }
        s0 = spindle_num;
        s1 = spindle_num;
        if (spindle_num ==-1){
            s0 = 0;
            s1 = motion_num_spindles - 1;
        }
        for (n = s0; n<=s1; n++){

	        emcmotStatus->spindle_status[n].brake = 0;
        }
	    break;

	case EMCMOT_SET_JOINT_COMP:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_JOINT_COMP for joint %d", joint_num);
	    if (joint == 0) {
		break;
	    }
	    if (joint->comp.entries >= EMCMOT_COMP_SIZE) {
		reportError(_("joint %d: too many compensation entries"), joint_num);
		break;
	    }
	    /* point to last entry */
	    comp_entry = &(joint->comp.array[joint->comp.entries]);
	    if (emcmotCommand->comp_nominal <= comp_entry[0].nominal) {
		reportError(_("joint %d: compensation values must increase"), joint_num);
		break;
	    }
	    /* store data to new entry */
	    comp_entry[1].nominal = emcmotCommand->comp_nominal;
	    comp_entry[1].fwd_trim = emcmotCommand->comp_forward;
	    comp_entry[1].rev_trim = emcmotCommand->comp_reverse;
	    /* calculate slopes from previous entry to the new one */
	    if ( comp_entry[0].nominal != -DBL_MAX ) {
		/* but only if the previous entry is "real" */
		tmp1 = comp_entry[1].nominal - comp_entry[0].nominal;
		comp_entry[0].fwd_slope =
		    (comp_entry[1].fwd_trim - comp_entry[0].fwd_trim) / tmp1;
		comp_entry[0].rev_slope =
		    (comp_entry[1].rev_trim - comp_entry[0].rev_trim) / tmp1;
	    } else {
		/* previous entry is at minus infinity, slopes are zero */
		comp_entry[0].fwd_trim = comp_entry[1].fwd_trim;
		comp_entry[0].rev_trim = comp_entry[1].rev_trim;
	    }
	    joint->comp.entries++;
	    break;

        case EMCMOT_SET_OFFSET:
            rtapi_print_msg(RTAPI_MSG_DBG, "SET_OFFSET");
            if (kinematicsSetTool) {
                /* the module applies the offset, so the point the joints
                   stand on changes with it */
                kinematicsSetTool(&emcmotCommand->tool_offset);
                emcmotToolOffsetChanged(&emcmotStatus->tool_offset,
                                        &emcmotCommand->tool_offset,
                                        &emcmotCommand->pos,
                                        emcmotCommand->have_point);
            }
            emcmotStatus->tool_offset = emcmotCommand->tool_offset;
            break;

	case EMCMOT_SET_AXIS_POSITION_LIMITS:
	    /* set the position limits for axis */
	    /* can be done at any time */
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_AXIS_POSITION_LIMITS %d", emcmotCommand->axis);
	    emcmot_config_change();
            if ((emcmotCommand->axis < 0) || (emcmotCommand->axis >= EMCMOT_MAX_AXIS)) {
                break;
            }
            axis_set_min_pos_limit(emcmotCommand->axis, emcmotCommand->minLimit);
            axis_set_max_pos_limit(emcmotCommand->axis, emcmotCommand->maxLimit);
	    break;

        case EMCMOT_SET_AXIS_VEL_LIMIT:
	    /* set the max axis vel */
	    /* can be done at any time */
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_AXIS_VEL_LIMITS %d", emcmotCommand->axis);
	    emcmot_config_change();
            if ((emcmotCommand->axis < 0) || (emcmotCommand->axis >= EMCMOT_MAX_AXIS)) {
                break;
            }
            axis_set_vel_limit(emcmotCommand->axis, emcmotCommand->vel);
            axis_set_ext_offset_vel_limit(emcmotCommand->axis, emcmotCommand->ext_offset_vel);
            break;

        case EMCMOT_SET_AXIS_ACC_LIMIT:
 	    /* set the max axis acc */
	    /* can be done at any time */
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_AXIS_ACC_LIMITS %d", emcmotCommand->axis);
	    emcmot_config_change();
            if ((emcmotCommand->axis < 0) || (emcmotCommand->axis >= EMCMOT_MAX_AXIS)) {
                break;
            }
            axis_set_acc_limit(emcmotCommand->axis, emcmotCommand->acc);
            axis_set_ext_offset_acc_limit(emcmotCommand->axis, emcmotCommand->ext_offset_acc);
            break;

		case EMCMOT_SET_AXIS_JERK_LIMIT:
			/* set the max axis jerk */
			/* can be done at any time */
			rtapi_print_msg(RTAPI_MSG_DBG, "SET_AXIS_JERK_LIMITS %d jerk(%f)", emcmotCommand->axis, emcmotCommand->jerk);
			emcmot_config_change();
			if ((emcmotCommand->axis < 0) || (emcmotCommand->axis >= EMCMOT_MAX_AXIS)) {
			break;
			}
			axis_set_jerk_limit(emcmotCommand->axis, emcmotCommand->jerk);
			break;

        case EMCMOT_SET_AXIS_LOCKING_JOINT:
	    rtapi_print_msg(RTAPI_MSG_DBG, "SET_AXIS_ACC_LOCKING_JOINT %d", emcmotCommand->axis);
	    emcmot_config_change();
            if ((emcmotCommand->axis < 0) || (emcmotCommand->axis >= EMCMOT_MAX_AXIS)) {
                break;
            }
            axis_set_locking_joint(emcmotCommand->axis, joint_num);
            break;

	case EMCMOT_SELECT_KINS_TYPE:
	    emcmot_config_change();
	    emcmotConfig->switchkins_type = emcmotCommand->switchkins_type;
	    emcmotConfig->switchkins_seq++;
	    break;

        case EMCMOT_SET_WORK_PLANE:
            /* in program order, after the moves before it; a frame jog under
               way keeps the frame it started in */
            rtapi_print_msg(RTAPI_MSG_DBG, "SET_WORK_PLANE");
            for (n = 0; n < 9; n++) {
                emcmotInternal->work_plane[n] = emcmotCommand->work_plane[n];
            }
            emcmotInternal->work_plane_active = emcmotCommand->work_plane_active;
            emcmotUpdateJogFrame();
            break;

        case EMCMOT_SET_JOG_FRAME:
            rtapi_print_msg(RTAPI_MSG_DBG, "SET_JOG_FRAME");
            if (emcmotCommand->jog_frame < EMC_JOG_FRAME_MACHINE
                || emcmotCommand->jog_frame > EMC_JOG_FRAME_TOOL) {
                reportError(_("unknown jog frame %d"), emcmotCommand->jog_frame);
                break;
            }
            if (emcmotCommand->jog_frame == emcmotStatus->jog_frame) {
                break;
            }
            /* not while a jog is under way, nor while one slows down: a
               jog in the new frame would move the same world axes at once.
               Planners left moving by leaving teleop mode are put at rest
               when teleop mode is entered again */
            if (axis_jog_is_active()
                || (emcmotStatus->motion_state == EMCMOT_MOTION_TELEOP
                    && axis_jog_is_moving())) {
                reportError(_("the jog frame cannot change while jogging"));
                break;
            }
            emcmotStatus->jog_frame = emcmotCommand->jog_frame;
            /* in force for a jog wheel count in this very cycle */
            emcmotUpdateJogFrame();
            break;

	default:
	    rtapi_print_msg(RTAPI_MSG_DBG, "UNKNOWN");
	    reportError(_("unrecognized command %d"), emcmotCommand->command);
	    emcmotStatus->commandStatus = EMCMOT_COMMAND_UNKNOWN_COMMAND;
	    break;
        case EMCMOT_SET_MAX_FEED_OVERRIDE:
            rtapi_print_msg(RTAPI_MSG_DBG, "SET_MAX_FEED_OVERRIDE");
            emcmot_config_change();
            emcmotConfig->maxFeedScale = emcmotCommand->maxFeedScale;
            break;
        case EMCMOT_SETUP_ARC_BLENDS:
            rtapi_print_msg(RTAPI_MSG_DBG, "SETUP_ARC_BLENDS");
            emcmot_config_change();
            emcmotConfig->arcBlendEnable = emcmotCommand->arcBlendEnable;
            emcmotConfig->arcBlendFallbackEnable = emcmotCommand->arcBlendFallbackEnable;
            emcmotConfig->arcBlendOptDepth = emcmotCommand->arcBlendOptDepth;
            emcmotConfig->arcBlendGapCycles = emcmotCommand->arcBlendGapCycles;
            emcmotConfig->arcBlendRampFreq = emcmotCommand->arcBlendRampFreq;
            emcmotConfig->arcBlendTangentKinkRatio = emcmotCommand->arcBlendTangentKinkRatio;
            break;
        case EMCMOT_SET_PROBE_ERR_INHIBIT:
            rtapi_print_msg(RTAPI_MSG_DBG, "SET_PROBE_ERR_INHIBIT");
            emcmot_config_change();
            emcmotConfig->inhibit_probe_jog_error = emcmotCommand->probe_jog_err_inhibit;
            emcmotConfig->inhibit_probe_home_error = emcmotCommand->probe_home_err_inhibit;
            break;

	}			/* end of: command switch */
	if (emcmotStatus->commandStatus != EMCMOT_COMMAND_OK) {
	    rtapi_print_msg(RTAPI_MSG_DBG, "ERROR: %d",
		emcmotStatus->commandStatus);
	}
	/* synch tail count */
	rtapi_seqlock_write_end(&emcmotStatus->tail, &emcmotStatus->head);
	rtapi_seqlock_write_end(&emcmotConfig->tail, &emcmotConfig->head);
	rtapi_seqlock_write_end(&emcmotInternal->tail, &emcmotInternal->head);

    }
    /* end of: if-new-command */

    return;
}


void emcmotCommandHandler(void *arg, long servo_period) {
    if (rtapi_mutex_try(&emcmotStruct->command_mutex) != 0) {
        // Failed to take the mutex, because it is held by Task.
        // This means Task is in the process of updating the command.
        // Give up for now, and try again on the next invocation.
        return;
    }
    emcmotCommandHandler_locked(arg, servo_period);
    rtapi_mutex_give(&emcmotStruct->command_mutex);
}
