/********************************************************************
* Description: release.c
*   Motion releases a joint (joint.N.release / joint.N.released).
*
*   While a joint is released motion does not command it: its commanded
*   position is its feedback every cycle, so the display, the kinematics
*   and the soft limit check see where it really is, and there is no
*   following error because there is no command to follow.  Something
*   else moves it (a drive in a mode of its own, a hand).  The axes whose
*   point depends on the joint ([JOINT_n]RELEASE_AXES) may not be moved
*   by a planner meanwhile.  Joints listed in [JOINT_n]RELEASE_WITH (a
*   gantry's two sides) go together.  A joint without RELEASE_AXES cannot
*   be released.  When the request drops the joint is taken back where it
*   stands, once the planners are at rest: the point is re-read from the
*   joints and the planners are moved onto it, as at a kinematics switch.
*
* License: GPL Version 2
* System: Linux
********************************************************************/

#include <rtapi.h>
#include <hal.h>

#include "../tp/tp.h"
#include "motion.h"
#include "mot_priv.h"
#include "homing.h"         // get_homing()
#include "axis.h"
#include "release.h"

// Mark strings for translation, but defer translation to userspace
#define _(s) (s)

/* bit n = joint n */
static unsigned released_mask;   /* released (EMCMOT_JOINT_RELEASED_BIT), until taken back */
static unsigned take_back_mask;  /* released, request dropped: to be taken back */
static unsigned refused_mask;    /* refused until the request drops */

static unsigned released_axes;   /* axes that depend on a released joint */
static double axis_ref[EMCMOT_MAX_AXIS];
static int ref_state = -1;       /* motion_state of the references; -1: none yet */
static int violated;

static unsigned cfg_axes[EMCMOT_MAX_JOINTS];  /* [JOINT_n]RELEASE_AXES */
static unsigned cfg_with[EMCMOT_MAX_JOINTS];  /* [JOINT_n]RELEASE_WITH */

/* from task, at the INI file's loading (EMCMOT_SET_JOINT_RELEASE; the
   command handler has checked joint_num) */
void release_configure(int joint_num, unsigned axes, unsigned with)
{
    cfg_axes[joint_num] = axes & ((1u << EMCMOT_MAX_AXIS) - 1);
    cfg_with[joint_num] = with & ~(1u << joint_num);
}

/* joint_num: a joint of the machine (the callers have checked it) */
int joint_is_released(int joint_num)
{
    return GET_JOINT_RELEASED_FLAG(&joints[joint_num]);
}

/* The first released joint that moves the axis: -1 if none */
int release_joint_of_axis(int axis_num)
{
    int joint_num;

    if (axis_num < 0 || axis_num >= EMCMOT_MAX_AXIS) {
        return -1;
    }
    for (joint_num = 0; joint_num < EMCMOT_MAX_JOINTS; joint_num++) {
        if ((released_mask & (1u << joint_num)) && (cfg_axes[joint_num] & (1u << axis_num))) {
            return joint_num;
        }
    }
    return -1;
}

/* the joint's flag bit and the masks together */
static void set_released(int joint_num, int on)
{
    SET_JOINT_RELEASED_FLAG(&joints[joint_num], on);
    if (on) {
        released_mask |= 1u << joint_num;
    } else {
        released_mask &= ~(1u << joint_num);
        take_back_mask &= ~(1u << joint_num);
    }
}

/* The axes whose point moves when a joint of mask moves */
static unsigned axes_of(unsigned mask)
{
    unsigned axes = 0;
    int joint_num;

    for (joint_num = 0; joint_num < EMCMOT_MAX_JOINTS; joint_num++) {
        if (mask & (1u << joint_num)) {
            axes |= cfg_axes[joint_num];
        }
    }
    return axes;
}

/* A joint not in mask that must be released with one in mask
   (RELEASE_WITH, either way round): -1 if none */
static int partner_of(unsigned mask)
{
    int r, k;

    for (r = 0; r < EMCMOT_MAX_JOINTS; r++) {
        if (!(mask & (1u << r))) {
            continue;
        }
        for (k = 0; k < EMCMOT_MAX_JOINTS; k++) {
            if (mask & (1u << k)) {
                continue;
            }
            if ((cfg_with[r] & (1u << k)) || (cfg_with[k] & (1u << r))) {
                return k;
            }
        }
    }
    return -1;
}

/* Reported, and nonzero, if the joint cannot be released */
static int cannot_release(int joint_num)
{
    if (IS_EXTRA_JOINT(joint_num)) {
        reportError(_("Can't release joint %d: it is not a kinematics joint."), joint_num);
    } else if (!GET_JOINT_ACTIVE_FLAG(&joints[joint_num])) {
        reportError(_("Can't release joint %d: it is not active."), joint_num);
    } else if (get_homing(joint_num)) {
        reportError(_("Can't release joint %d: it is homing."), joint_num);
    } else if (!cfg_axes[joint_num]) {
        reportError(_("Can't release joint %d: [JOINT_%d] has no RELEASE_AXES."),
                    joint_num, joint_num);
    } else {
        return 0;
    }
    return 1;
}

static void take_refs(double *pcmd_p[])
{
    int axis_num;

    for (axis_num = 0; axis_num < EMCMOT_MAX_AXIS; axis_num++) {
        axis_ref[axis_num] = *pcmd_p[axis_num];
    }
    ref_state = emcmotStatus->motion_state;
    violated = 0;
}

/* in process_inputs, right after pos_fb: the command is the feedback,
   before the following error is computed */
void release_hold_at_fb(emcmot_joint_t *joint)
{
    joint->pos_cmd = joint->pos_fb;
    joint->coarse_pos = joint->pos_fb;
    joint->vel_cmd = 0.0;
    joint->acc_cmd = 0.0;
}

static int planners_at_rest(void)
{
    switch (emcmotStatus->motion_state) {
    case EMCMOT_MOTION_COORD:
        return tpIsDone(&emcmotInternal->coord_tp) && GET_MOTION_INPOS_FLAG();
    case EMCMOT_MOTION_TELEOP:
        return !axis_jog_is_active() && GET_MOTION_INPOS_FLAG();
    default:
        return 1;
    }
}

/* Take back the joints whose request dropped: the point is re-read from
   the joints, as at a kinematics switch */
static void take_back(double *pcmd_p[])
{
    int joint_num, first = 0;

    while (!(take_back_mask & (1u << first))) {
        first++;
    }

    if (emcmotStatus->motion_state == EMCMOT_MOTION_COORD
        || emcmotStatus->motion_state == EMCMOT_MOTION_TELEOP) {
        double joint_pos[EMCMOT_MAX_JOINTS] = {0,};
        for (joint_num = 0; joint_num < emcmotConfig->numJoints; joint_num++) {
            joint_pos[joint_num] = joints[joint_num].coarse_pos;
        }
        if (reanchor_pose(joint_pos, NULL) != 0) {
            reportError(_("Can't take back joint %d: the kinematics cannot find the position."), first);
            SET_MOTION_ERROR_FLAG(1);
            emcmotInternal->enabling = 0;
        }
        axis_sync_teleop_tp_to_carte_pos(0, pcmd_p);
        for (joint_num = 0; joint_num < NO_OF_KINS_JOINTS; joint_num++) {
            cubicDrain(&(joints[joint_num].cubic));
        }
    }
    emcmotStatus->release_takeback_joint = first;
    for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
        if (take_back_mask & (1u << joint_num)) {
            set_released(joint_num, 0);
            emcmotStatus->release_takebacks++;
            joints[joint_num].free_tp.curr_pos = joints[joint_num].pos_cmd;
            joints[joint_num].free_tp.pos_cmd = joints[joint_num].pos_cmd;
        }
    }
    released_axes = axes_of(released_mask);
}

/* once a cycle, after set_operating_mode: requests, take-back, pins */
void release_update(double *pcmd_p[])
{
    unsigned want = 0, before = released_mask;
    int joint_num;

    for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
        unsigned bit = 1u << joint_num;
        int req = hal_get_bool(emcmot_hal_data->joint[joint_num].release);
        if (!req) {
            refused_mask &= ~bit;
        }
        if (released_mask & bit) {
            /* released: taken back while the request is down */
            if (req) {
                take_back_mask &= ~bit;
            } else {
                take_back_mask |= bit;
            }
        } else if (req && !(refused_mask & bit)) {
            want |= bit;
        }
    }

    if (want) {
        int refused = 0, partner = -1;
        for (joint_num = 0; joint_num < ALL_JOINTS && !refused; joint_num++) {
            if (want & (1u << joint_num)) {
                refused = cannot_release(joint_num);
            }
        }
        if (!refused) {
            partner = partner_of(released_mask | want);
        }
        for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
            if (!(want & (1u << joint_num))) {
                continue;
            }
            if (refused) {
                refused_mask |= 1u << joint_num;
            } else if (partner >= 0) {
                reportError(_("Can't release joint %d without joint %d."), joint_num, partner);
                refused_mask |= 1u << joint_num;
            } else {
                set_released(joint_num, 1);
                release_hold_at_fb(&joints[joint_num]);
            }
        }
        if (!refused && partner < 0) {
            released_axes = axes_of(released_mask);
        }
    }

    if (take_back_mask && planners_at_rest()) {
        take_back(pcmd_p);
    }

    if (released_mask != before || ref_state != (int)emcmotStatus->motion_state) {
        take_refs(pcmd_p);
    }
    if (released_mask != before) {
        for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
            hal_set_bool(emcmot_hal_data->joint[joint_num].released,
                         (released_mask >> joint_num) & 1u);
        }
    }
}

/* in get_pos_cmds, after the planners: the released joints stay at their
   feedback; a planner moving an axis of theirs is an error */
void release_after_pos_cmds(double *pcmd_p[])
{
    int joint_num, axis_num;

    if (!released_mask) {
        return;
    }
    for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
        emcmot_joint_t *joint = &joints[joint_num];
        if (!GET_JOINT_RELEASED_FLAG(joint)) {
            continue;
        }
        release_hold_at_fb(joint);
        joint->jerk_cmd = 0.0;
        joint->free_tp.curr_pos = joint->pos_fb;
        joint->free_tp.pos_cmd = joint->pos_fb;
        joint->free_tp.curr_vel = 0.0;
        joint->free_tp.enable = 0;
    }
    /* the references are this motion_state's: release_update takes new
       ones at every change, and motion_state changes only before it */
    if (!released_axes || violated || !GET_MOTION_ENABLE_FLAG()
        || (emcmotStatus->motion_state != EMCMOT_MOTION_COORD
            && emcmotStatus->motion_state != EMCMOT_MOTION_TELEOP)) {
        return;
    }
    for (axis_num = 0; axis_num < EMCMOT_MAX_AXIS; axis_num++) {
        /* exact: a planner at rest repeats its command bit for bit */
        if ((released_axes & (1u << axis_num)) && *pcmd_p[axis_num] != axis_ref[axis_num]) {
            reportError(_("Stopped: axis %c must not move while joint %d is released."),
                        "XYZABCUVW"[axis_num], release_joint_of_axis(axis_num));
            violated = 1;
            SET_MOTION_ERROR_FLAG(1);
            emcmotInternal->enabling = 0;
            return;
        }
    }
}
