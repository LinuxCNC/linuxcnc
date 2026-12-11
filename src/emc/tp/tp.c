/********************************************************************
* Description: tp.c
*   Trajectory planner based on TC elements
*
*   Derived from a work by Fred Proctor & Will Shackleford
*
* Author:
* License: GPL Version 2
* System: Linux
*
* Copyright (c) 2004 All rights reserved.
********************************************************************/
#include <rtapi.h>              /* rtapi_print_msg */
#include <rtapi_math.h>
#include <posemath.h>           /* Geometry types & functions */
#include <emcpose.h>
#include <motion_types.h>
#include "../motion/motion.h"
#include "../motion/mot_priv.h"
#include "tp.h"
#include "tc.h"
#include "spherical_arc.h"
#include "blendmath.h"
//KLUDGE Don't include all of emc.hh here, just hand-copy the TERM COND
//definitions until we can break the emc constants out into a separate file.
//#include "emc.hh"
#define EMC_TRAJ_TERM_COND_STOP  0
#define EMC_TRAJ_TERM_COND_EXACT 1
#define EMC_TRAJ_TERM_COND_BLEND 2

/**
 * @section tpdebugflags TP debugging flags
 * Enable / disable various debugging functions here.
 * These flags control debug printing from RTAPI. These functions are
 * admittedly kludged on top of the existing rtapi_print framework. As written,
 * though, it's an easy way to selectively compile functions as static or not,
 * and selectively compile in assertions and debug printing.
 */

#include "tp_debug.h"
#include "sp_scurve.h"
#include "ruckig_wrapper.h"
// FIXME: turn off this feature, which causes blends between rapids to
// use the feed override instead of the rapid override
#undef TP_SHOW_BLENDS

#define TP_OPTIMIZATION_LAZY

emcmot_status_t *emcmotStatus;
emcmot_config_t *emcmotConfig;
emcmot_command_t *emcmotCommand;
emcmot_hal_data_t *emcmot_hal_data;

#ifndef GET_TRAJ_PLANNER_TYPE
#define GET_TRAJ_PLANNER_TYPE() (emcmotStatus->planner_type)

#define SET_TRAK_PLANNER_TYPE(tp) (emcmotStatus->planner_type = tp)

#endif

#define GET_TRAJ_HOME_USE_TP() (emcmotStatus->home_use_tp)

//==========================================================
// tp module interface
// motmod function ptrs for functions called by tp:
static void(  *_DioWrite)(int,char);
static void(  *_AioWrite)(int,double);
static void(  *_SetRotaryUnlock)(int,int);
static int (  *_GetRotaryIsUnlocked)(int);
static double(*_axis_get_vel_limit)(int);
static double(*_axis_get_acc_limit)(int);

void tpMotFunctions(void(  *pDioWrite)(int,char)
                   ,void(  *pAioWrite)(int,double)
                   ,void(  *pSetRotaryUnlock)(int,int)
                   ,int (  *pGetRotaryIsUnlocked)(int)
                   ,double(*paxis_get_vel_limit)(int)
                   ,double(*paxis_get_acc_limit)(int)
                   )
{
    _DioWrite            = pDioWrite;
    _AioWrite            = pAioWrite;
    _SetRotaryUnlock     = pSetRotaryUnlock;
    _GetRotaryIsUnlocked = pGetRotaryIsUnlocked;
    _axis_get_vel_limit  = paxis_get_vel_limit;
    _axis_get_acc_limit  = paxis_get_acc_limit;
}

void tpMotData(emcmot_status_t *pstatus
              ,emcmot_config_t *pconfig
              )
{
    emcmotStatus = pstatus;
    emcmotConfig = pconfig;
}
//=========================================================

/** static function primitives (ugly but less of a pain than moving code around)*/
STATIC int tpComputeBlendVelocity(
        TC_STRUCT const *tc,
        TC_STRUCT const *nexttc,
        double v_target_this,
        double v_target_next,
        double *v_blend_this,
        double *v_blend_next,
        double *v_blend_net);
 
STATIC int tpComputeBlendSCurveVelocity(
        TC_STRUCT const *tc,
        TC_STRUCT const *nexttc,
        double target_vel_this,
        double target_vel_next,
        double *v_blend_this,
        double *v_blend_next,
        double *v_blend_net);

STATIC double estimateParabolicBlendPerformance(
        TP_STRUCT const *tp,
        TC_STRUCT const *tc,
        TC_STRUCT const *nexttc);

STATIC int tpCheckEndCondition(TP_STRUCT const * const tp, TC_STRUCT * const tc, TC_STRUCT const * const nexttc, int in_overlap, int scurve);

STATIC int tpUpdateCycle(TP_STRUCT * const tp,
        TC_STRUCT * const tc, TC_STRUCT const * const nexttc, int* mode, int in_overlap);

STATIC int tpRunOptimization(TP_STRUCT * const tp);

STATIC inline int tpAddSegmentToQueue(TP_STRUCT * const tp, TC_STRUCT * const tc, int inc_id);

STATIC inline double tpGetMaxTargetVel(TP_STRUCT const * const tp, TC_STRUCT const * const tc);

/**
 * @section tpcheck Internal state check functions.
 * These functions compartmentalize some of the messy state checks.
 * Hopefully this makes changes easier to track as much of the churn will be on small functions.
 */

/**
 * Returns true if there is motion along ABC or UVW axes, false otherwise.
 */
STATIC int tcRotaryMotionCheck(TC_STRUCT const * const tc) {
    switch (tc->motion_type) {
        //Note lack of break statements due to every path returning
        case TC_RIGIDTAP:
            return false;
        case TC_LINEAR:
            if (tc->coords.line.abc.tmag_zero && tc->coords.line.uvw.tmag_zero) {
                return false;
            } else {
                return true;
            }
        case TC_CIRCULAR:
            if (tc->coords.circle.abc.tmag_zero && tc->coords.circle.uvw.tmag_zero) {
                return false;
            } else {
                return true;
            }
        case TC_SPHERICAL:
            return true;
        case TC_JOINT:
            return true;
        default:
            tp_debug_print("Unknown motion type!\n");
            return false;
    }
}


/**
 * @section tpgetset Internal Get/Set functions
 * @brief Calculation / status functions for commonly used values.
 * These functions return the "actual" values of things like a trajectory
 * segment's feed override, while taking into account the status of tp itself.
 */



/**
 * Wrapper to bounds-check the tangent kink ratio from HAL.
 */
STATIC double tpGetTangentKinkRatio(void) {
    const double max_ratio = 0.7071;
    const double min_ratio = 0.001;

    return fmax(fmin(emcmotConfig->arcBlendTangentKinkRatio,max_ratio),min_ratio);
}

STATIC int tpGetMachineAccelBounds(PmCartesian  * const acc_bound) {
    if (!acc_bound) {
        return TP_ERR_FAIL;
    }

    acc_bound->x = _axis_get_acc_limit(0); //0==>x
    acc_bound->y = _axis_get_acc_limit(1); //1==>y
    acc_bound->z = _axis_get_acc_limit(2); //2==>z
    return TP_ERR_OK;
}


STATIC int tpGetMachineVelBounds(PmCartesian  * const vel_bound) {
    if (!vel_bound) {
        return TP_ERR_FAIL;
    }

    vel_bound->x = _axis_get_vel_limit(0); //0==>x
    vel_bound->y = _axis_get_vel_limit(1); //1==>y
    vel_bound->z = _axis_get_vel_limit(2); //2==>z
    return TP_ERR_OK;
}

STATIC int tpGetMachineActiveLimit(double * const act_limit, PmCartesian const * const bounds) {
    if (!act_limit) {
        return TP_ERR_FAIL;
    }
    //Start with max accel value
    *act_limit = fmax(fmax(bounds->x,bounds->y),bounds->z);

    // Compare only with active axes
    if (bounds->x > 0) {
        *act_limit = fmin(*act_limit, bounds->x);
    }
    if (bounds->y > 0) {
        *act_limit = fmin(*act_limit, bounds->y);
    }
    if (bounds->z > 0) {
        *act_limit = fmin(*act_limit, bounds->z);
    }
    tp_debug_print(" arc blending a_max=%f\n", *act_limit);
    return TP_ERR_OK;
}


/**
 * Get a segment's feed scale based on the current planner state and emcmotStatus.
 * @note depends on emcmotStatus for system information.
 */
STATIC double tpGetFeedScale(TP_STRUCT const * const tp,
        TC_STRUCT const * const tc) {
    if (!tc) {
        return 0.0;
    }
    //All reasons to disable feed override go here
    bool pausing = tp->pausing && (tc->synchronized == TC_SYNC_NONE || tc->synchronized == TC_SYNC_VELOCITY);
    bool aborting = tp->aborting;
    if (pausing)  {
        tc_debug_print("pausing\n");
        return 0.0;
    } else if (aborting) {
        tc_debug_print("aborting\n");
        return 0.0;
    } else if (tc->synchronized == TC_SYNC_POSITION ) {
        return 1.0;
    } else if (tc->is_blending) {
        //KLUDGE: Don't allow feed override to keep blending from overruning max velocity
        return fmin(emcmotStatus->net_feed_scale, 1.0);
    } else {
        return emcmotStatus->net_feed_scale;
    }
}


/**
 * Get target velocity for a tc based on the trajectory planner state.
 * This gives the requested velocity, capped by the segments maximum velocity.
 */
STATIC inline double tpGetRealTargetVel(TP_STRUCT const * const tp,
        TC_STRUCT const * const tc) {

    if (!tc) {
        return 0.0;
    }
    // Start with the scaled target velocity based on the current feed scale
    double v_target = tc->synchronized ? tc->target_vel : tc->reqvel;

    // Get the maximum allowed target velocity, and make sure we're below it
    return fmin(v_target * tpGetFeedScale(tp,tc), tpGetMaxTargetVel(tp, tc));
}


STATIC inline double getMaxFeedScale(TC_STRUCT const * tc)
{
    //All reasons to disable feed override go here
    if (tc && tc->synchronized == TC_SYNC_POSITION ) {
        return 1.0;
    } else {
        return emcmotConfig->maxFeedScale;
    }
}


/**
 * Get the worst-case target velocity for a segment based on the trajectory planner state.
 * Note that this factors in the user-specified velocity limit.
 */
STATIC inline double tpGetMaxTargetVel(TP_STRUCT const * const tp, TC_STRUCT const * const tc)
{
    double max_scale = emcmotConfig->maxFeedScale;
    if (tc->is_blending) {
        //KLUDGE: Don't allow feed override to keep blending from overruning max velocity
        max_scale = fmin(max_scale, 1.0);
    }
    double v_max_target = tcGetMaxTargetVel(tc, max_scale);

    /* Check if the velocity limit applies and clip the maximum
     * velocity. The vLimit is from the max velocity slider, and should
     * restrict the maximum velocity during non-synced moves and velocity
     * synchronization. However, position-synced moves have the target velocity
     * computed in the TP, so it would disrupt position tracking to apply this
     * limit here. Canon scales vLimit per move, 0 for no limit.
     */
    if (tc->vlimit_scale > 0.0 && tc->synchronized != TC_SYNC_POSITION) {
        v_max_target = fmin(v_max_target, tp->vLimit * tc->vlimit_scale);
    }

    return v_max_target;
}


/* whether two lines are one line cut in two: every axis moves as far per
   unit of progress where the one ends as where the other starts, the
   rotaries among them, so that no axis changes speed where the one runs
   on into the other */
STATIC int tcLinesCollinear(TC_STRUCT const * const prev_tc, TC_STRUCT const * const tc)
{
    const double COLLINEAR_EPSILON = 1e-6;
    const PmCartLine *a[3] = {&prev_tc->coords.line.xyz, &prev_tc->coords.line.abc, &prev_tc->coords.line.uvw};
    const PmCartLine *b[3] = {&tc->coords.line.xyz, &tc->coords.line.abc, &tc->coords.line.uvw};
    double off = 0.0, most = 0.0;
    int n;

    if (prev_tc->motion_type != TC_LINEAR || tc->motion_type != TC_LINEAR
            || prev_tc->indexer_jnum != -1 || tc->indexer_jnum != -1
            || prev_tc->target < TP_POS_EPSILON || tc->target < TP_POS_EPSILON) {
        return 0;
    }
    for (n = 0; n < 3; n++) {
        PmCartesian ra, rb, d;
        pmCartScalMult(&a[n]->uVec, a[n]->tmag * tcLineRate(prev_tc, prev_tc->target) / prev_tc->target, &ra);
        pmCartScalMult(&b[n]->uVec, b[n]->tmag * tcLineRate(tc, 0.0) / tc->target, &rb);
        pmCartCartSub(&rb, &ra, &d);
        off = fmax(off, pmCartAbsMax(&d));
        most = fmax(most, fmax(pmCartAbsMax(&ra), pmCartAbsMax(&rb)));
    }
    return off <= COLLINEAR_EPSILON * most;
}

/**
 * Get final velocity for a tc based on the trajectory planner state.
 * This function factors in the feed override and TC limits. It clamps the
 * final velocity to the maximum velocity and the next segment's target velocity
 */
STATIC inline double tpGetRealFinalVel(TP_STRUCT const * const tp,
        TC_STRUCT const * const tc, TC_STRUCT const * const nexttc) {
    /* If we're stepping, then it doesn't matter what the optimization says, we want to end at a stop.
     * If the term_cond gets changed out from under us, detect this and force final velocity to zero
     */

    if (emcmotStatus->stepping || tc->term_cond != TC_TERM_COND_TANGENT || tp->reverse_run) {
        return 0.0;
    }

    // Get target velocities for this segment and next segment
    double v_target_this = tpGetRealTargetVel(tp, tc);
    double v_target_next = 0.0;
    if (nexttc) {
        v_target_next = tpGetRealTargetVel(tp, nexttc);
    }

    tc_debug_print("v_target_next = %f\n",v_target_next);
    // Limit final velocity to minimum of this and next target velocities
    double v_target = fmin(v_target_this, v_target_next);
    return fmin(tc->finalvel, v_target);
}

/**
 * Convert the 2-part spindle position and sign to a signed double.
 */
STATIC inline double tpGetSignedSpindlePosition(spindle_status_t *status) {
	int spindle_dir;
	double spindle_pos;
	spindle_dir = status->direction;
	spindle_pos = status->spindleRevs;
    if (spindle_dir < 0.0) {
        spindle_pos*=-1.0;
    }
    return spindle_pos;
}

/**
 * @section tpaccess tp class-like API
 */

/* space for trajectory planner queues, plus 10 more for safety */
/*! \todo FIXME-- default is used; dynamic is not honored */
	TC_STRUCT queueTcSpace[DEFAULT_TC_QUEUE_SIZE + 10];

/**
 * Create the trajectory planner structure with an empty queue.
 */

int tpCreate(TP_STRUCT * const tp, int _queueSize,int id)
{
    (void)id;
    if (0 == tp) {
        return TP_ERR_FAIL;
    }

    if (_queueSize <= 0) {
        tp->queueSize = TP_DEFAULT_QUEUE_SIZE;
    } else {
        tp->queueSize = _queueSize;
    }
    TC_STRUCT * const tcSpace = queueTcSpace;

    /* touch the queue now, outside the servo thread: without mlockall each
       new page would fault in the first time a move lands on it */
    memset(queueTcSpace, 0, sizeof(queueTcSpace));

    /* create the queue */
    if (-1 == tcqCreate(&tp->queue, tp->queueSize, tcSpace)) {
        return TP_ERR_FAIL;
    }

    /* init the rest of our data */
    return tpInit(tp);
}

/**
 * Clears any potential DIO toggles and anychanged.
 * If any DIOs need to be changed: dios[i] = 1, DIO needs to get turned on, -1
 * = off
 */
int tpClearDIOs(TP_STRUCT * const tp) {
    //XXX: All IO's will be flushed on next synced aio/dio! Is it ok?
    int i;
    tp->syncdio.anychanged = 0;
    tp->syncdio.dio_mask = 0;
    tp->syncdio.aio_mask = 0;
    for (i = 0; i < emcmotConfig->numDIO; i++) {
        tp->syncdio.dios[i] = 0;
    }
    for (i = 0; i < emcmotConfig->numAIO; i++) {
        tp->syncdio.aios[i] = 0;
    }

    return TP_ERR_OK;
}

/* Return borrowed pool planners before a queue reset (tcqInit), which drops the
 * slots without going through tpCompleteSegment. Without this the active
 * segment's pool slot stays in_use forever, exhausting the pool over repeated
 * clears/aborts. Safe on an empty queue (tcqLen <= 0; tcCleanupRuckig ignores
 * NULL). */
STATIC void tpReleaseQueuedPlanners(TP_STRUCT * const tp)
{
    int n = tcqLen(&tp->queue);
    int i;
    for (i = 0; i < n; i++) {
        TC_STRUCT *tc = tcqItem(&tp->queue, i);
        if (tc) {
            tcCleanupRuckig(tc);
        }
    }
}

/**
 *    "Soft initialize" the trajectory planner tp.
 *    This is a "soft" initialization in that TP_STRUCT configuration
 *    parameters (cycleTime, vMax, and aMax) are left alone, but the queue is
 *    cleared, and the flags are set to an empty, ready queue. The currentPos
 *    is left alone, and goalPos is set to this position.  This function is
 *    intended to put the motion queue in the state it would be if all queued
 *    motions finished at the current position.
 */
/* What the planner knows in joint space belongs to the queue: with the
   queue reset, the queue end is no longer at those joints, no segment is
   left to hand its end joints out, and no joint segment is waiting. */
STATIC void tpForgetJoints(TP_STRUCT * const tp)
{
    tp->queue_end_joints_valid = 0;
    tp->joint_end_valid = 0;
    tp->joint_segments_queued = 0;
}

int tpClear(TP_STRUCT * const tp)
{
    tpReleaseQueuedPlanners(tp);
    tcqInit(&tp->queue);
    tp->queueSize = 0;
    tp->goalPos = tp->currentPos;
    tpForgetJoints(tp);
    // Clear out status ID's
    tp->nextId = 0;
    tp->execId = 0;
    struct state_tag_t tag = {};
    tp->execTag = tag;
    tp->motionType = 0;
    tp->done = 1;
    tp->depth = tp->activeDepth = 0;
    tp->aborting = 0;
    tp->pausing = 0;
    tp->reverse_run = 0;
    tp->synchronized = 0;
    tp->uu_per_rev = 0.0;
    emcmotStatus->current_vel = 0.0;
    emcmotStatus->requested_vel = 0.0;
    emcmotStatus->distance_to_go = 0.0;
    ZERO_EMC_POSE(emcmotStatus->dtg);

    // equivalent to: SET_MOTION_INPOS_FLAG(1):
    emcmotStatus->motionFlag |= EMCMOT_MOTION_INPOS_BIT;

    return tpClearDIOs(tp);
}

/**
 * Fully initialize the tp structure.
 * Sets tp configuration to default values and calls tpClear to create a fresh,
 * empty queue.
 */
int tpInit(TP_STRUCT * const tp)
{
    tp->cycleTime = 0.0;
    //Velocity limits
    tp->vLimit = 0.0;
    tp->ini_maxvel = 0.0;
    tp->ini_maxjerk = 0.0;
    //Accelerations
    tp->aLimit = 0.0;
    PmCartesian acc_bound;
    //FIXME this acceleration bound isn't valid (nor is it used)
    if (emcmotStatus == 0) {
       rtapi_print("!!!tpInit: NULL emcmotStatus, bye\n\n");
       return -1;
    }
    tpGetMachineAccelBounds(&acc_bound);
    tpGetMachineActiveLimit(&tp->aMax, &acc_bound);
    //Angular limits
    tp->wMax = 0.0;
    tp->wDotMax = 0.0;

    tp->spindle.offset = 0.0;
    tp->spindle.revs = 0.0;
    tp->spindle.overrun_cycles = 0;
    tp->spindle.overrun_revs = 0.0;
    tp->spindle.overrun_reported = 0;
    tp->spindle.waiting_for_index = MOTION_INVALID_ID;
    tp->spindle.waiting_for_atspeed = MOTION_INVALID_ID;
    tp->spindle.pending_offset = 0.0;
    tp->spindle.angle_hold_pending = 0;

    tp->reverse_run = TC_DIR_FORWARD;
    tp->termCond = TC_TERM_COND_PARABOLIC;
    tp->tolerance = 0.0;

    ZERO_EMC_POSE(tp->currentPos);

    PmCartesian vel_bound;
    tpGetMachineVelBounds(&vel_bound);
    tpGetMachineActiveLimit(&tp->vMax, &vel_bound);

    return tpClear(tp);
}

/**
 * Set the cycle time for the trajectory planner.
 */
int tpSetCycleTime(TP_STRUCT * const tp, double secs)
{
    if (0 == tp || secs <= 0.0) {
        return TP_ERR_FAIL;
    }

    tp->cycleTime = secs;

    /* initialize/update S-curve planner with cycle time */
    /* This is called in tpmod, where sp_scurve functions are used */
    if (sp_scurve_init(secs) != 0) {
        rtapi_print_msg(RTAPI_MSG_ERR, "tpSetCycleTime: sp_scurve_init() failed with cycle_time=%f\n", secs);
        // Not a fatal error, S-curve functionality may just be unavailable
    }

    return TP_ERR_OK;
}

/**
 * Set requested velocity and absolute maximum velocity (bounded by machine).
 * This is called before adding lines or circles, specifying vMax (the velocity
 * requested by the F word) and ini_maxvel, the max velocity possible before
 * meeting a machine constraint caused by an AXIS's max velocity.  (the TP is
 * allowed to go up to this high when feed override >100% is requested)  These
 * settings apply to subsequent moves until changed.
 */
int tpSetVmax(TP_STRUCT * const tp, double vMax, double ini_maxvel)
{
    if (0 == tp || vMax <= 0.0 || ini_maxvel <= 0.0) {
        return TP_ERR_FAIL;
    }

    tp->vMax = vMax;
    tp->ini_maxvel = ini_maxvel;

    return TP_ERR_OK;
}

/**
 * Set the tool tip maximum velocity.
 * This is the [TRAJ]MAX_LINEAR_VELOCITY. This should be the max velocity of
 * const the TOOL TIP, not necessarily any particular axis. This applies to
 * subsequent moves until changed.
 */
int tpSetVlimit(TP_STRUCT * const tp, double vLimit)
{
    if (!tp) return TP_ERR_FAIL;

    if (vLimit < 0.)
        tp->vLimit = 0.;
    else
        tp->vLimit = vLimit;

    return TP_ERR_OK;
}

/** Sets the max acceleration for the trajectory planner. */
int tpSetAmax(TP_STRUCT * const tp, double aMax)
{
    if (0 == tp || aMax <= 0.0) {
        return TP_ERR_FAIL;
    }

    tp->aMax = aMax;

    return TP_ERR_OK;
}

/**
 * Sets the id that will be used for the next appended motions.
 * nextId is incremented so that the next time a motion is appended its id will
 * be one more than the previous one, modulo a signed int. If you want your own
 * ids for each motion, call this before each motion you append and stick what
 * you want in here.
 */
int tpSetId(TP_STRUCT * const tp, int id)
{

    if (!MOTION_ID_VALID(id)) {
        rtapi_print_msg(RTAPI_MSG_ERR, "tpSetId: invalid motion id %d\n", id);
        return TP_ERR_FAIL;
    }

    if (0 == tp) {
        return TP_ERR_FAIL;
    }

    tp->nextId = id;

    return TP_ERR_OK;
}

/** Returns the id of the last motion that is currently
  executing.*/
int tpGetExecId(TP_STRUCT * const tp)
{
    if (0 == tp) {
        return TP_ERR_FAIL;
    }

    return tp->execId;
}

struct state_tag_t tpGetExecTag(TP_STRUCT * const tp)
{
    if (0 == tp) {
        struct state_tag_t empty = {};
        return empty;
    }

    return tp->execTag;
}


/**
 * Sets the termination condition for all subsequent queued moves.
 * If cond is TC_TERM_COND_STOP, motion comes to a stop before a subsequent move
 * begins. If cond is TC_TERM_COND_PARABOLIC, the following move is begun when the
 * current move slows below a calculated blend velocity.
 */
int tpSetTermCond(TP_STRUCT * const tp, int cond, double tolerance)
{
    if (!tp) {
        return TP_ERR_FAIL;
    }

    switch (cond) {
        //Purposeful waterfall for now
        case TC_TERM_COND_PARABOLIC:
        case TC_TERM_COND_TANGENT:
        case TC_TERM_COND_EXACT:
        case TC_TERM_COND_STOP:
            tp->termCond = cond;
            tp->tolerance = tolerance;
            break;
        default:
            //Invalid condition
            return  -1;
    }

    return TP_ERR_OK;
}

/**
 * Used to tell the tp the initial position.
 * It sets the current position AND the goal position to be the same.  Used
 * only at TP initialization and when switching modes.
 */
int tpSetPos(TP_STRUCT * const tp, EmcPose const * const pos)
{
    if (0 == tp) {
        return TP_ERR_FAIL;
    }

    int res_invalid = tpSetCurrentPos(tp, pos);
    if (res_invalid) {
        return TP_ERR_FAIL;
    }

    tp->goalPos = *pos;
    return TP_ERR_OK;
}


/**
 * Set current position.
 * It sets the current position AND the goal position to be the same.  Used
 * only at TP initialization and when switching modes.
 */
int tpSetCurrentPos(TP_STRUCT * const tp, EmcPose const * const pos)
{
    if (0 == tp) {
        return TP_ERR_FAIL;
    }

    if (emcPoseValid(pos)) {
        tp->currentPos = *pos;
        return TP_ERR_OK;
    } else {
        rtapi_print_msg(RTAPI_MSG_ERR, "Tried to set invalid pose in tpSetCurrentPos on id %d!"
                "pos is %.12g, %.12g, %.12g\n",
                tp->execId,
                pos->tran.x,
                pos->tran.y,
                pos->tran.z);
        return TP_ERR_INVALID;
    }
}


int tpAddCurrentPos(TP_STRUCT * const tp, EmcPose const * const disp)
{
    if (!tp || !disp) {
        return TP_ERR_MISSING_INPUT;
    }

    if (emcPoseValid(disp)) {
        emcPoseSelfAdd(&tp->currentPos, disp);
        return TP_ERR_OK;
    } else {
        rtapi_print_msg(RTAPI_MSG_ERR, "Tried to set invalid pose in tpAddCurrentPos on id %d!"
                "disp is %.12g, %.12g, %.12g\n",
                tp->execId,
                disp->tran.x,
                disp->tran.y,
                disp->tran.z);
        return TP_ERR_INVALID;
    }
}


/**
 * Check for valid tp before queueing additional moves.
 */
int tpErrorCheck(TP_STRUCT const * const tp) {

    if (!tp) {
        rtapi_print_msg(RTAPI_MSG_ERR, "TP is null\n");
        return TP_ERR_FAIL;
    }
    if (tp->aborting) {
        rtapi_print_msg(RTAPI_MSG_ERR, "TP is aborting\n");
        return TP_ERR_FAIL;
    }
    return TP_ERR_OK;
}


/**
 * Find the "peak" velocity a segment can achieve if its velocity profile is triangular.
 * This is used to estimate blend velocity, though by itself is not enough
 * (since requested velocity and max velocity could be lower).
 */
STATIC double tpCalculateTriangleVel(TC_STRUCT const *tc) {
    //Compute peak velocity for blend calculations
    double acc_scaled = tcGetTangentialMaxAccel(tc);
    double length = tc->target;
    if (!tc->finalized) {
        // blending may remove up to 1/2 of the segment
        length /= 2.0;
    }
    return findVPeak(acc_scaled, length);
}

/**
 * Handles the special case of blending into an unfinalized segment.
 * The problem here is that the last segment in the queue can always be cut
 * short by a blend to the next segment. However, we can only ever consume at
 * most 1/2 of the segment. This function computes the worst-case final
 * velocity the previous segment can have, if we want to exactly stop at the
 * halfway point.
 */
STATIC double tpCalculateOptimizationInitialVel(TP_STRUCT const * const tp, TC_STRUCT * const tc)
{
    double acc_scaled = tcGetTangentialMaxAccel(tc);
    double triangle_vel = findVPeak(acc_scaled, tc->target);
    double max_vel = tpGetMaxTargetVel(tp, tc);
    tp_debug_json_start(tpCalculateOptimizationInitialVel);
    tp_debug_json_double(triangle_vel);
    tp_debug_json_end();
    return fmin(triangle_vel, max_vel);
}

/**
 * Find the "peak" velocity a segment can achieve if its velocity profile is triangular.
 * This is used to estimate blend velocity, though by itself is not enough
 * (since requested velocity and max velocity could be lower).
 */
STATIC double tpCalculateSCurveVel(TC_STRUCT const *tc) {
    //Compute peak velocity for blend calculations
    double acc_scaled = tcGetTangentialMaxAccel(tc);
    double length = tc->target;
    if (!tc->finalized) {
        // blending may remove up to 1/2 of the segment
        length /= 2.0;
    }
    return findSCurveVPeak(acc_scaled, emcmotStatus->jerk, length);
}

/**
 * Handles the special case of blending into an unfinalized segment.
 * The problem here is that the last segment in the queue can always be cut
 * short by a blend to the next segment. However, we can only ever consume at
 * most 1/2 of the segment. This function computes the worst-case final
 * velocity the previous segment can have, if we want to exactly stop at the
 * halfway point.
 */
STATIC double tpCalculateOptimizationSCurveInitialVel(TP_STRUCT const * const tp, TC_STRUCT * const tc)
{
    double acc_scaled = tcGetTangentialMaxAccel(tc);
    double maxjerk = fmin(tc->maxjerk, emcmotStatus->jerk);
    double scurve_vel = findSCurveVPeak(acc_scaled, maxjerk, tc->target);
    double max_vel = tpGetMaxTargetVel(tp, tc);
    tp_debug_json_start(tpCalculateOptimizationSCurveInitialVel);
    tp_debug_json_double(scurve_vel);
    tp_debug_json_end();
    return fmin(scurve_vel, max_vel);
}

/**
 * Initialize a blend arc from its parent segments.
 * This copies and initializes properties from the previous and next segments to
 * initialize a blend arc. This function does not handle connecting the
 * segments together, however.
 */
STATIC int tpInitBlendArcFromPrev(TP_STRUCT const * const tp,
				  TC_STRUCT const * const prev_tc,
				  TC_STRUCT* const blend_tc,
				  double vel,
				  double ini_maxvel,
				  double acc,
                  double ini_maxjerk)
{

#ifdef TP_SHOW_BLENDS
    int canon_motion_type = EMC_MOTION_TYPE_ARC;
#else
    int canon_motion_type = prev_tc->canon_motion_type;
#endif

    tcInit(blend_tc,
            TC_SPHERICAL,
            canon_motion_type,
            tp->cycleTime,
            prev_tc->enables,
            false); // NOTE: blend arc never needs the atspeed flag, since the previous line will have it (and cannot be consumed).

    // Copy over state data from TP
    tcSetupState(blend_tc, tp);

    // Set kinematics parameters from blend calculations
    tcSetupMotion(blend_tc,
            vel,
            ini_maxvel,
            acc,
            ini_maxjerk);

    // Skip syncdio setup since this blend extends the previous line
    blend_tc->syncdio =		// enqueue the list of DIOs
	prev_tc->syncdio;	// that need toggling
    blend_tc->vlimit_scale = prev_tc->vlimit_scale;

    // find "helix" length for target
    double length;
    arcLength(&blend_tc->coords.arc.xyz, &length);
    tp_info_print("blend tc length = %f\n",length);
    blend_tc->target = length;
    blend_tc->nominal_length = length;

    // Set the blend arc to be tangent to the next segment
    tcSetTermCond(blend_tc, NULL, TC_TERM_COND_TANGENT);

    //NOTE: blend arc radius and everything else is finalized, so set this to 1.
    //In the future, radius may be adjustable.
    tcFinalizeLength(blend_tc);

    // copy state tag from previous segment during blend motion
    blend_tc->tag = prev_tc->tag;

    return TP_ERR_OK;
}

STATIC int tcSetLineXYZ(TC_STRUCT * const tc, PmCartLine const * const line)
{

    //Update targets with new arc length
    if (!line || tc->motion_type != TC_LINEAR) {
        return TP_ERR_FAIL;
    }
    if (!tc->coords.line.abc.tmag_zero || !tc->coords.line.uvw.tmag_zero) {
        rtapi_print_msg(RTAPI_MSG_ERR, "SetLineXYZ does not supportABC or UVW motion\n");
        return TP_ERR_FAIL;
    }

    tc->coords.line.xyz = *line;
    tc->target = line->tmag;
    return TP_ERR_OK;
}


static inline int find_max_element(double arr[], int sz)
{
    if (sz < 1) {
        return -1;
    }
    // Assumes at least one element
    int max_idx = 0;
    int idx;
    for (idx = 0; idx < sz; ++idx) {
        if (arr[idx] > arr[max_idx]) {
            max_idx = idx;
        }
    }
    return max_idx;
}

/**
 * Compare performance of blend arc and equivalent tangent speed.
 * If we can go faster by assuming the segments are already tangent (and
 * slowing down some), then prefer this over using the blend arc. This is
 * mostly useful for some odd arc-to-arc cases where the blend arc becomes very
 * short (and therefore slow).
 */
STATIC tc_blend_type_t tpChooseBestBlend(TP_STRUCT const * const tp,
        TC_STRUCT * const prev_tc,
        TC_STRUCT * const tc,
        TC_STRUCT * const blend_tc)
{
    if (!tc || !prev_tc) {
        return NO_BLEND;
    }

    // Can't blend segments that are explicitly disallowed
    switch  (prev_tc->term_cond)
    {
    case TC_TERM_COND_EXACT:
    case TC_TERM_COND_STOP:
        return NO_BLEND;
    }

    // Compute performance measures ("perf_xxx") for each method. This is
    // basically the blend velocity. However, because parabolic blends require
    // halving the acceleration of both blended segments, they in effect slow
    // down the next and previous blends as well. We model this loss by scaling
    // the blend velocity down to find an "equivalent" velocity.
    double perf_parabolic = estimateParabolicBlendPerformance(tp, prev_tc, tc) / 2.0;
    double perf_tangent = prev_tc->kink_vel;
    double perf_arc_blend = blend_tc ? blend_tc->maxvel : 0.0;

    tp_debug_print("Blend performance: parabolic %f, tangent %f, arc_blend %f, ",
                   perf_parabolic,
                   perf_tangent,
                   perf_arc_blend);

    // KLUDGE Order the performance measurements so that they match the enum values
    double perf[3] = {perf_parabolic, perf_tangent, perf_arc_blend};
    tc_blend_type_t best_blend = find_max_element(perf, 3);

    switch (best_blend) {
        case PARABOLIC_BLEND: // parabolic
            tp_debug_print("using parabolic blend\n");
            tcRemoveKinkProperties(prev_tc, tc);
            tcSetTermCond(prev_tc, tc, TC_TERM_COND_PARABOLIC);
            break;
        case TANGENT_SEGMENTS_BLEND: // tangent
            tp_debug_print("using approximate tangent blend\n");
            // NOTE: acceleration / velocity reduction is done dynamically in functions that access TC_STRUCT properties
            tcSetTermCond(prev_tc, tc, TC_TERM_COND_TANGENT);
            break;
        case ARC_BLEND: // arc blend
            tp_debug_print("using blend arc\n");
            tcRemoveKinkProperties(prev_tc, tc);

            break;
        case NO_BLEND:
            break;
    }
    return best_blend;
}


STATIC __attribute__((__noinline__))
tp_err_t tpCreateLineArcBlend(TP_STRUCT * const tp, TC_STRUCT * const prev_tc, TC_STRUCT * const tc, TC_STRUCT * const blend_tc)
{
    tp_debug_print("-- Starting LineArc blend arc --\n");

    PmCartesian acc_bound, vel_bound;

    //Get machine limits
    tpGetMachineAccelBounds(&acc_bound);
    tpGetMachineVelBounds(&vel_bound);

    //Populate blend geometry struct
    BlendGeom3 geom;
    BlendParameters param;
    BlendPoints3 points_approx;
    BlendPoints3 points_exact;

    int res_init = blendInit3FromLineArc(&geom, &param,
            prev_tc,
            tc,
            &acc_bound,
            &vel_bound,
            emcmotConfig->maxFeedScale);

    if (res_init != TP_ERR_OK) {
        tp_debug_print("blend init failed with code %d, aborting blend arc\n",
                res_init);
        return res_init;
    }

    // Check for coplanarity based on binormal and tangents
    int coplanar = pmUnitCartsColinear(&geom.binormal,
            &tc->coords.circle.xyz.normal);

    if (!coplanar) {
        tp_debug_print("aborting arc, not coplanar\n");
        return TP_ERR_FAIL;
    }

    int res_param = blendComputeParameters(&param);

    int res_points = blendFindPoints3(&points_approx, &geom, &param);

    int res_post = blendLineArcPostProcess(&points_exact,
            &points_approx,
            &param,
            &geom, &prev_tc->coords.line.xyz,
            &tc->coords.circle.xyz);

    //Catch errors in blend setup
    if (res_init || res_param || res_points || res_post) {
        tp_debug_print("Got %d, %d, %d, %d for init, param, points, post, aborting arc\n",
                res_init,
                res_param,
                res_points,
                res_post);
        return TP_ERR_FAIL;
    }

    /* If blend calculations were successful, then we're ready to create the
     * blend arc.
     */

    if (points_exact.trim2 > param.phi2_max) {
        tp_debug_print("trim2 %f > phi2_max %f, aborting arc...\n",
                points_exact.trim2,
                param.phi2_max);
        return TP_ERR_FAIL;
    }

    blendCheckConsume(&param, &points_exact, prev_tc, emcmotConfig->arcBlendGapCycles);
    //Store working copies of geometry
    PmCartLine line1_temp = prev_tc->coords.line.xyz;
    PmCircle circ2_temp = tc->coords.circle.xyz;

    // Change lengths of circles
    double new_len1 = line1_temp.tmag - points_exact.trim1;
    int res_stretch1 = pmCartLineStretch(&line1_temp,
            new_len1,
            false);

    double phi2_new = tc->coords.circle.xyz.angle - points_exact.trim2;

    tp_debug_print("phi2_new = %f\n",phi2_new);
    int res_stretch2 = pmCircleStretch(&circ2_temp,
            phi2_new,
            true);
    //TODO create blends
    if (res_stretch1 || res_stretch2) {
        tp_debug_print("segment resize failed, aborting arc\n");
        return TP_ERR_FAIL;
    }

    //Get exact start and end points to account for spiral in arcs
    pmCartLinePoint(&line1_temp,
            line1_temp.tmag,
            &points_exact.arc_start);
    pmCirclePoint(&circ2_temp,
            0.0,
            &points_exact.arc_end);
    //TODO deal with large spiral values, or else detect and fall back?

    blendPoints3Print(&points_exact);
    int res_arc = arcFromBlendPoints3(&blend_tc->coords.arc.xyz,
            &points_exact,
            &geom,
            &param);
    if (res_arc < 0) {
        tp_debug_print("arc creation failed, aborting arc\n");
        return TP_ERR_FAIL;
    }

    // Note that previous restrictions don't allow ABC or UVW movement, so the
    // end and start points should be identical
    blend_tc->coords.arc.abc = prev_tc->coords.line.abc.end;
    blend_tc->coords.arc.uvw = prev_tc->coords.line.uvw.end;

    //set the max velocity to v_plan, since we'll violate constraints otherwise.
    tpInitBlendArcFromPrev(tp, prev_tc, blend_tc, param.v_req,
            param.v_plan, param.a_max, fmin(tc->maxjerk, prev_tc->maxjerk));

    int res_tangent = checkTangentAngle(&circ2_temp,
            &blend_tc->coords.arc.xyz,
            &geom,
            &param,
            tp->cycleTime,
            true);

    if (res_tangent < 0) {
        tp_debug_print("failed tangent check, aborting arc...\n");
        return TP_ERR_FAIL;
    }

    if (tpChooseBestBlend(tp, prev_tc, tc, blend_tc) != ARC_BLEND) {
        return TP_ERR_NO_ACTION;
    }

    tp_debug_print("Passed all tests, updating segments\n");
    //TODO refactor to pass consume to connect function
    if (param.consume) {
        //Since we're consuming the previous segment, pop the last line off of the queue
        int res_pop = tcqPopBack(&tp->queue);
        if (res_pop) {
            tp_debug_print("failed to pop segment, aborting arc\n");
            return TP_ERR_FAIL;
        }
    } else {
        tcSetLineXYZ(prev_tc, &line1_temp);
        //KLUDGE the previous segment is still there, so we don't need the at-speed flag on the blend too
        blend_tc->atspeed=0;
    }
    tcSetCircleXYZ(tc, &circ2_temp);

    tcSetTermCond(prev_tc, tc, TC_TERM_COND_TANGENT);

    return TP_ERR_OK;
}


STATIC __attribute__((__noinline__))
tp_err_t tpCreateArcLineBlend(TP_STRUCT * const tp, TC_STRUCT * const prev_tc, TC_STRUCT * const tc, TC_STRUCT * const blend_tc)
{

    tp_debug_print("-- Starting ArcLine blend arc --\n");
    PmCartesian acc_bound, vel_bound;

    //Get machine limits
    tpGetMachineAccelBounds(&acc_bound);
    tpGetMachineVelBounds(&vel_bound);

    //Populate blend geometry struct
    BlendGeom3 geom;
    BlendParameters param;
    BlendPoints3 points_approx;
    BlendPoints3 points_exact;
    param.consume = 0;

    int res_init = blendInit3FromArcLine(&geom, &param,
            prev_tc,
            tc,
            &acc_bound,
            &vel_bound,
            emcmotConfig->maxFeedScale);
    if (res_init != TP_ERR_OK) {
        tp_debug_print("blend init failed with code %d, aborting blend arc\n",
                res_init);
        return res_init;
    }

    // Check for coplanarity based on binormal
    int coplanar = pmUnitCartsColinear(&geom.binormal,
            &prev_tc->coords.circle.xyz.normal);

    if (!coplanar) {
        tp_debug_print("aborting arc, not coplanar\n");
        return TP_ERR_FAIL;
    }

    int res_param = blendComputeParameters(&param);

    int res_points = blendFindPoints3(&points_approx, &geom, &param);

    int res_post = blendArcLinePostProcess(&points_exact,
            &points_approx,
            &param,
            &geom, &prev_tc->coords.circle.xyz,
            &tc->coords.line.xyz);

    //Catch errors in blend setup
    if (res_init || res_param || res_points || res_post) {
        tp_debug_print("Got %d, %d, %d, %d for init, param, points, post\n",
                res_init,
                res_param,
                res_points,
                res_post);
        return TP_ERR_FAIL;
    }

    blendCheckConsume(&param, &points_exact, prev_tc, emcmotConfig->arcBlendGapCycles);

    /* If blend calculations were successful, then we're ready to create the
     * blend arc.
     */

    // Store working copies of geometry
    PmCircle circ1_temp = prev_tc->coords.circle.xyz;
    PmCartLine line2_temp = tc->coords.line.xyz;

    // Update start and end points of segment copies
    double phi1_new = circ1_temp.angle - points_exact.trim1;

    if (points_exact.trim1 > param.phi1_max) {
        tp_debug_print("trim1 %f > phi1_max %f, aborting arc...\n",
                points_exact.trim1,
                param.phi1_max);
        return TP_ERR_FAIL;
    }

    int res_stretch1 = pmCircleStretch(&circ1_temp,
            phi1_new,
            false);
    if (res_stretch1 != TP_ERR_OK) {
        return TP_ERR_FAIL;
    }

    double new_len2 = tc->target - points_exact.trim2;
    int res_stretch2 = pmCartLineStretch(&line2_temp,
            new_len2,
            true);

    if (res_stretch1 || res_stretch2) {
        tp_debug_print("segment resize failed, aborting arc\n");
        return TP_ERR_FAIL;
    }

    pmCirclePoint(&circ1_temp,
            circ1_temp.angle,
            &points_exact.arc_start);

    pmCartLinePoint(&line2_temp,
            0.0,
            &points_exact.arc_end);

    blendPoints3Print(&points_exact);

    int res_arc = arcFromBlendPoints3(&blend_tc->coords.arc.xyz, &points_exact, &geom, &param);
    if (res_arc < 0) {
        return TP_ERR_FAIL;
    }

    // Note that previous restrictions don't allow ABC or UVW movement, so the
    // end and start points should be identical
    blend_tc->coords.arc.abc = tc->coords.line.abc.start;
    blend_tc->coords.arc.uvw = tc->coords.line.uvw.start;

    //set the max velocity to v_plan, since we'll violate constraints otherwise.
    tpInitBlendArcFromPrev(tp, prev_tc, blend_tc, param.v_req,
            param.v_plan, param.a_max, fmin(tc->maxjerk, prev_tc->maxjerk));

    int res_tangent = checkTangentAngle(&circ1_temp, &blend_tc->coords.arc.xyz, &geom, &param, tp->cycleTime, false);
    if (res_tangent) {
        tp_debug_print("failed tangent check, aborting arc...\n");
        return TP_ERR_FAIL;
    }

    if (tpChooseBestBlend(tp, prev_tc, tc, blend_tc) != ARC_BLEND) {
        return TP_ERR_NO_ACTION;
    }

    tp_debug_print("Passed all tests, updating segments\n");

    tcSetCircleXYZ(prev_tc, &circ1_temp);
    tcSetLineXYZ(tc, &line2_temp);

    //Cleanup any mess from parabolic
    tc->blend_prev = 0;
    blend_tc->atspeed=0;
    tcSetTermCond(prev_tc, tc, TC_TERM_COND_TANGENT);
    return TP_ERR_OK;
}

STATIC __attribute__((__noinline__))
tp_err_t tpCreateArcArcBlend(TP_STRUCT * const tp, TC_STRUCT * const prev_tc, TC_STRUCT * const tc, TC_STRUCT * const blend_tc)
{

    tp_debug_print("-- Starting ArcArc blend arc --\n");
    //TODO type checks
    int colinear = pmUnitCartsColinear(&prev_tc->coords.circle.xyz.normal,
            &tc->coords.circle.xyz.normal);
    if (!colinear) {
        // Fail out if not collinear
        tp_debug_print("arc abort: not coplanar\n");
        return TP_ERR_FAIL;
    }

    PmCartesian acc_bound, vel_bound;

    //Get machine limits
    tpGetMachineAccelBounds(&acc_bound);
    tpGetMachineVelBounds(&vel_bound);

    //Populate blend geometry struct
    BlendGeom3 geom;
    BlendParameters param;
    BlendPoints3 points_approx;
    BlendPoints3 points_exact;

    int res_init = blendInit3FromArcArc(&geom, &param,
            prev_tc,
            tc,
            &acc_bound,
            &vel_bound,
            emcmotConfig->maxFeedScale);

    if (res_init != TP_ERR_OK) {
        tp_debug_print("blend init failed with code %d, aborting blend arc\n",
                res_init);
        return res_init;
    }

    int coplanar1 = pmUnitCartsColinear(&geom.binormal,
            &prev_tc->coords.circle.xyz.normal);

    if (!coplanar1) {
        tp_debug_print("aborting blend arc, arc id %d is not coplanar with binormal\n", prev_tc->id);
        return TP_ERR_FAIL;
    }

    int coplanar2 = pmUnitCartsColinear(&geom.binormal,
            &tc->coords.circle.xyz.normal);
    if (!coplanar2) {
        tp_debug_print("aborting blend arc, arc id %d is not coplanar with binormal\n", tc->id);
        return TP_ERR_FAIL;
    }



    int res_param = blendComputeParameters(&param);
    int res_points = blendFindPoints3(&points_approx, &geom, &param);

    int res_post = blendArcArcPostProcess(&points_exact,
            &points_approx,
            &param,
            &geom, &prev_tc->coords.circle.xyz,
            &tc->coords.circle.xyz);

    //Catch errors in blend setup
    if (res_init || res_param || res_points || res_post) {
        tp_debug_print("Got %d, %d, %d, %d for init, param, points, post\n",
                res_init,
                res_param,
                res_points,
                res_post);

        return TP_ERR_FAIL;
    }

    blendCheckConsume(&param, &points_exact, prev_tc, emcmotConfig->arcBlendGapCycles);

    /* If blend calculations were successful, then we're ready to create the
     * blend arc. Begin work on temp copies of each circle here:
     */

    double phi1_new = prev_tc->coords.circle.xyz.angle - points_exact.trim1;
    double phi2_new = tc->coords.circle.xyz.angle - points_exact.trim2;

    // TODO pare down this debug output
    tp_debug_print("phi1_new = %f, trim1 = %f\n", phi1_new, points_exact.trim1);
    tp_debug_print("phi2_new = %f, trim2 = %f\n", phi2_new, points_exact.trim2);

    if (points_exact.trim1 > param.phi1_max) {
        tp_debug_print("trim1 %f > phi1_max %f, aborting arc...\n",
                points_exact.trim1,
                param.phi1_max);
        return TP_ERR_FAIL;
    }

    if (points_exact.trim2 > param.phi2_max) {
        tp_debug_print("trim2 %f > phi2_max %f, aborting arc...\n",
                points_exact.trim2,
                param.phi2_max);
        return TP_ERR_FAIL;
    }

    //Store working copies of geometry
    PmCircle circ1_temp = prev_tc->coords.circle.xyz;
    PmCircle circ2_temp = tc->coords.circle.xyz;

    int res_stretch1 = pmCircleStretch(&circ1_temp,
            phi1_new,
            false);
    if (res_stretch1 != TP_ERR_OK) {
        return TP_ERR_FAIL;
    }

    int res_stretch2 = pmCircleStretch(&circ2_temp,
            phi2_new,
            true);
    if (res_stretch1 || res_stretch2) {
        tp_debug_print("segment resize failed, aborting arc\n");
        return TP_ERR_FAIL;
    }

    //Get exact start and end points to account for spiral in arcs
    pmCirclePoint(&circ1_temp,
            circ1_temp.angle,
            &points_exact.arc_start);
    pmCirclePoint(&circ2_temp,
            0.0,
            &points_exact.arc_end);

    tp_debug_print("Modified arc points\n");
    blendPoints3Print(&points_exact);
    int res_arc = arcFromBlendPoints3(&blend_tc->coords.arc.xyz, &points_exact, &geom, &param);
    if (res_arc < 0) {
        return TP_ERR_FAIL;
    }

    // Note that previous restrictions don't allow ABC or UVW movement, so the
    // end and start points should be identical
    blend_tc->coords.arc.abc = prev_tc->coords.circle.abc.end;
    blend_tc->coords.arc.uvw = prev_tc->coords.circle.uvw.end;

    //set the max velocity to v_plan, since we'll violate constraints otherwise.
    tpInitBlendArcFromPrev(tp, prev_tc, blend_tc, param.v_req,
            param.v_plan, param.a_max, fmin(tc->maxjerk, prev_tc->maxjerk));

    int res_tangent1 = checkTangentAngle(&circ1_temp, &blend_tc->coords.arc.xyz, &geom, &param, tp->cycleTime, false);
    int res_tangent2 = checkTangentAngle(&circ2_temp, &blend_tc->coords.arc.xyz, &geom, &param, tp->cycleTime, true);
    if (res_tangent1 || res_tangent2) {
        tp_debug_print("failed tangent check, aborting arc...\n");
        return TP_ERR_FAIL;
    }

    if (tpChooseBestBlend(tp, prev_tc, tc, blend_tc) != ARC_BLEND) {
        return TP_ERR_NO_ACTION;
    }

    tp_debug_print("Passed all tests, updating segments\n");

    tcSetCircleXYZ(prev_tc, &circ1_temp);
    tcSetCircleXYZ(tc, &circ2_temp);

    //Cleanup any mess from parabolic
    tc->blend_prev = 0;
    blend_tc->atspeed=0;
    tcSetTermCond(prev_tc, tc, TC_TERM_COND_TANGENT);
    return TP_ERR_OK;
}


STATIC __attribute__((__noinline__))
tp_err_t tpCreateLineLineBlend(TP_STRUCT * const tp, TC_STRUCT * const prev_tc,
        TC_STRUCT * const tc, TC_STRUCT * const blend_tc)
{

    tp_debug_print("-- Starting LineLine blend arc --\n");
    PmCartesian acc_bound, vel_bound;

    //Get machine limits
    tpGetMachineAccelBounds(&acc_bound);
    tpGetMachineVelBounds(&vel_bound);

    // Setup blend data structures
    BlendGeom3 geom;
    BlendParameters param;
    BlendPoints3 points;

    int res_init = blendInit3FromLineLine(&geom, &param,
            prev_tc,
            tc,
            &acc_bound,
            &vel_bound,
            emcmotConfig->maxFeedScale);

    if (res_init != TP_ERR_OK) {
        tp_debug_print("blend init failed with code %d, aborting blend arc\n",
                res_init);
        return res_init;
    }

    int res_blend = blendComputeParameters(&param);
    if (res_blend != TP_ERR_OK) {
        return res_blend;
    }

    blendFindPoints3(&points, &geom, &param);

    blendCheckConsume(&param, &points, prev_tc, emcmotConfig->arcBlendGapCycles);

    // Set up actual blend arc here
    int res_arc = arcFromBlendPoints3(&blend_tc->coords.arc.xyz, &points, &geom, &param);
    if (res_arc < 0) {
        return TP_ERR_FAIL;
    }

    // Note that previous restrictions don't allow ABC or UVW movement, so the
    // end and start points should be identical
    blend_tc->coords.arc.abc = prev_tc->coords.line.abc.end;
    blend_tc->coords.arc.uvw = prev_tc->coords.line.uvw.end;

    //set the max velocity to v_plan, since we'll violate constraints otherwise.
    tpInitBlendArcFromPrev(tp, prev_tc, blend_tc, param.v_req,
            param.v_plan, param.a_max, fmin(tc->maxjerk, prev_tc->maxjerk));

    tp_debug_print("blend_tc target_vel = %g\n", blend_tc->target_vel);

    if (tpChooseBestBlend(tp, prev_tc, tc, blend_tc) != ARC_BLEND) {
        return TP_ERR_NO_ACTION;
    }

    int retval = TP_ERR_FAIL;

    //TODO refactor to pass consume to connect function
    if (param.consume) {
        //Since we're consuming the previous segment, pop the last line off of the queue
        retval = tcqPopBack(&tp->queue);
        if (retval) {
            //This is unrecoverable since we've already changed the line. Something is wrong if we get here...
            rtapi_print_msg(RTAPI_MSG_ERR, "PopBack failed\n");
            return TP_ERR_FAIL;
        }
        //Since the blend arc meets the end of the previous line, we only need
        //to "connect" to the next line
        retval = tcConnectBlendArc(NULL, tc, &points.arc_start, &points.arc_end);
    } else {
        //TODO refactor connect function to stretch lines and check for bad stretching
        tp_debug_print("keeping previous line\n");
        retval = tcConnectBlendArc(prev_tc, tc, &points.arc_start, &points.arc_end);
        blend_tc->atspeed=0;
    }
    return retval;
}


/**
 * Add a newly created motion segment to the tp queue.
 * Returns an error code if the queue operation fails, otherwise adds a new
 * segment to the queue and updates the end point of the trajectory planner.
 */
STATIC inline int tpAddSegmentToQueue(TP_STRUCT * const tp, TC_STRUCT * const tc, int inc_id) {

    tc->id = tp->nextId;
    if (tcqPut(&tp->queue, tc) == -1) {
        rtapi_print_msg(RTAPI_MSG_ERR, "tcqPut failed.\n");
        return TP_ERR_FAIL;
    }
    if (inc_id) {
        tp->nextId++;
    }

    // Store end of current move as new final goal of TP
    // KLUDGE: endpoint is garbage for rigid tap since it's supposed to retract past the start point.
    if (tc->motion_type != TC_RIGIDTAP) {
        tcGetEndpoint(tc, &tp->goalPos);
    }
    tp->done = 0;
    tp->depth = tcqLen(&tp->queue);
    //Fixing issue with duplicate id's?
    tp_debug_print("Adding TC id %d of type %d, total length %0.08f\n",tc->id,tc->motion_type,tc->target);

    return TP_ERR_OK;
}

/* one line in pieces runs on through them, whatever axes it moves and
   whether or not corners are blended with arcs: true where the new piece
   is set to run on from the one before */
STATIC int tpRunOn(TC_STRUCT * const prev_tc, TC_STRUCT * const tc)
{
    if (!prev_tc || emcmotConfig->arcBlendOptDepth < 2 || prev_tc->term_cond == TC_TERM_COND_STOP
            || prev_tc->steer_n || tc->steer_n
            || prev_tc->progress > prev_tc->target / 2.0 || !tcLinesCollinear(prev_tc, tc)) {
        return 0;
    }
    tcSetTermCond(prev_tc, tc, TC_TERM_COND_TANGENT);
    tcSetKinkProperties(prev_tc, tc, fmin(tcGetMaxTargetVel(prev_tc, getMaxFeedScale(prev_tc)),
                tcGetMaxTargetVel(tc, getMaxFeedScale(tc))), 0.0);
    return 1;
}

/* a line run by the angle of a swing blends with nothing: it stops at
   whatever it does not run on from or into; a line steered through a pole
   stops at both ends */
STATIC void tpStopAtWarp(TC_STRUCT * const prev_tc, TC_STRUCT * const tc)
{
    if (prev_tc && (prev_tc->warp_stretch > 0.0 || tc->warp_stretch > 0.0
                || prev_tc->steer_n || tc->steer_n)) {
        tcSetTermCond(prev_tc, tc, TC_TERM_COND_STOP);
    }
}

STATIC int handleModeChange(TC_STRUCT * const prev_tc, TC_STRUCT * const tc)
{
    if (!tc || !prev_tc) {
        return TP_ERR_FAIL;
    }
    if ((prev_tc->canon_motion_type == EMC_MOTION_TYPE_TRAVERSE) ^
            (tc->canon_motion_type == EMC_MOTION_TYPE_TRAVERSE)) {
        tp_debug_print("Blending disabled: can't blend between rapid and feed motions\n");
        tcSetTermCond(prev_tc, tc, TC_TERM_COND_STOP);
    }
    if (prev_tc->synchronized != TC_SYNC_POSITION &&
            tc->synchronized == TC_SYNC_POSITION) {
        tp_debug_print("Blending disabled: changing spindle sync mode from %d to %d\n",
                prev_tc->synchronized,
                tc->synchronized);
        tcSetTermCond(prev_tc, tc, TC_TERM_COND_STOP);
    }
    return TP_ERR_OK;
}

STATIC int tpSetupSyncedIO(TP_STRUCT * const tp, TC_STRUCT * const tc) {
    if (tp->syncdio.anychanged != 0) {
        tc->syncdio = tp->syncdio; //enqueue the list of DIOs that need toggling
        tpClearDIOs(tp); // clear out the list, in order to prepare for the next time we need to use it
        return TP_ERR_OK;
    } else {
        tc->syncdio.anychanged = 0;
        return TP_ERR_NO_ACTION;
    }


}


/**
 * Adds a rigid tap cycle to the motion queue.
 */
int tpAddRigidTap(TP_STRUCT * const tp,
        EmcPose end,
        double vel,
        double ini_maxvel,
        double acc,
        double ini_maxjerk,
        unsigned char enables,
        double scale,
        struct state_tag_t tag) {

    if (tpErrorCheck(tp)) {
        return TP_ERR_FAIL;
    }

    tp_info_print("== AddRigidTap ==\n");

    if(!tp->synchronized) {
        rtapi_print_msg(RTAPI_MSG_ERR, "Cannot add unsynchronized rigid tap move.\n");
        return TP_ERR_FAIL;
    }

    TC_STRUCT tc = {0};

    /* Initialize rigid tap move.
     * NOTE: rigid tapping does not have a canonical type.
     * NOTE: always need atspeed since this is a synchronized movement.
     * */
    tcInit(&tc,
            TC_RIGIDTAP,
            0,
            tp->cycleTime,
            enables,
            1);
    tc.tag = tag;

    // Setup any synced IO for this move
    tpSetupSyncedIO(tp, &tc);

    // Copy over state data from the trajectory planner
    tcSetupState(&tc, tp);

    // Copy in motion parameters
    tcSetupMotion(&tc,
            vel,
            ini_maxvel,
            acc,
            ini_maxjerk);

    tp->queue_end_joints_valid = 0;

    // Setup rigid tap geometry
    pmRigidTapInit(&tc.coords.rigidtap,
            &tp->goalPos,
            &end, scale);
    tc.target = pmRigidTapTarget(&tc.coords.rigidtap, tp->uu_per_rev);

    // Force exact stop mode after rigid tapping regardless of TP setting
    tcSetTermCond(&tc, NULL, TC_TERM_COND_STOP);

    TC_STRUCT *prev_tc;
    //Assume non-zero error code is failure
    prev_tc = tcqLast(&tp->queue);
    tpStopAtWarp(prev_tc, &tc);
    tcFinalizeLength(prev_tc);
    tcFlagEarlyStop(prev_tc, &tc);
    int retval = tpAddSegmentToQueue(tp, &tc, true);
    tpRunOptimization(tp);
    return retval;
}

STATIC blend_type_t tpCheckBlendArcType(
        TC_STRUCT const * const prev_tc,
        TC_STRUCT const * const tc) {

    if (!prev_tc || !tc) {
        tp_debug_print("prev_tc or tc doesn't exist\n");
        return BLEND_NONE;
    }

    //If exact stop, we don't compute the arc
    if (prev_tc->term_cond != TC_TERM_COND_PARABOLIC) {
        // term_cond is signed int; use %d (cppcheck invalidPrintfArgType_uint)
        tp_debug_print("Wrong term cond = %d\n", prev_tc->term_cond);
        return BLEND_NONE;
    }

    //If we have any rotary axis motion, then don't create a blend arc
    if (tcRotaryMotionCheck(tc) || tcRotaryMotionCheck(prev_tc)) {
        tp_debug_print("One of the segments has rotary motion, aborting blend arc\n");
        return BLEND_NONE;
    }

    if (tc->finalized || prev_tc->finalized) {
        tp_debug_print("Can't create blend when segment lengths are finalized\n");
        return BLEND_NONE;
    }

    // motion_type is signed int; use %d (cppcheck invalidPrintfArgType_uint)
    tp_debug_print("Motion types: prev_tc = %d, tc = %d\n",
            prev_tc->motion_type,tc->motion_type);
    //If not linear blends, we can't easily compute an arc
    if ((prev_tc->motion_type == TC_LINEAR) && (tc->motion_type == TC_LINEAR)) {
        return BLEND_LINE_LINE;
    } else if (prev_tc->motion_type == TC_LINEAR && tc->motion_type == TC_CIRCULAR) {
        return BLEND_LINE_ARC;
    } else if (prev_tc->motion_type == TC_CIRCULAR && tc->motion_type == TC_LINEAR) {
        return BLEND_ARC_LINE;
    } else if (prev_tc->motion_type == TC_CIRCULAR && tc->motion_type == TC_CIRCULAR) {
        return BLEND_ARC_ARC;
    } else {
        return BLEND_NONE;
    }
}


/**
 * Based on the nth and (n-1)th segment, find a safe final velocity for the (n-1)th segment.
 * This function also caps the target velocity if velocity ramping is enabled. If we
 * don't do this, then the linear segments (with higher tangential
 * acceleration) will speed up and slow down to reach their target velocity,
 * creating "humps" in the velocity profile.
 */
STATIC int tpComputeOptimalVelocity(TP_STRUCT const * const tp, TC_STRUCT * const tc, TC_STRUCT * const prev1_tc) {
    //Calculate the maximum starting velocity vs_back of segment tc, given the
    //trajectory parameters
    double acc_this = tcGetTangentialMaxAccel(tc);

    // Find the reachable velocity of tc, moving backwards in time
    // Calculate max start speed that can decelerate to tc->finalvel within tc->target
    double vs_back;
    if(GET_TRAJ_PLANNER_TYPE() == 1){
        // S-curve mode: use findSCurveMaxStartSpeed for reverse velocity optimization
        // Use minimum of segment's max jerk and system max jerk to ensure limits are not exceeded
        double maxjerk = fmin(tc->maxjerk, emcmotStatus->jerk);
        double vs_back2 = pmSqrt(pmSq(tc->finalvel) + 2.0 * acc_this * tc->target);
        if(findSCurveMaxStartSpeed(tc->target, tc->finalvel, acc_this, maxjerk, &vs_back) != 1){
            // S-curve calculation failed, use conservative estimate (at least maintain finalvel)
            vs_back = tc->finalvel;
        }
        vs_back = fmin(vs_back, vs_back2);
    } else {
        // Trapezoidal mode: v^2 = v0^2 + 2as
        vs_back = pmSqrt(pmSq(tc->finalvel) + 2.0 * acc_this * tc->target);
    }
    // Find the reachable velocity of prev1_tc, moving forwards in time

    double vf_limit_this = tc->maxvel;
    double vf_limit_prev = prev1_tc->maxvel;
    if (prev1_tc->kink_vel >=0  && prev1_tc->term_cond == TC_TERM_COND_TANGENT) {
        // Only care about kink_vel with tangent segments
        vf_limit_prev = fmin(vf_limit_prev, prev1_tc->kink_vel);
    }
    //Limit the PREVIOUS velocity by how much we can overshoot into
    double vf_limit = fmin(vf_limit_this, vf_limit_prev);

    if (vs_back >= vf_limit ) {
        //If we've hit the requested velocity, then prev_tc is definitely a "peak"
        vs_back = vf_limit;
        prev1_tc->optimization_state = TC_OPTIM_AT_MAX;
        tp_debug_print("found peak due to v_limit %f\n", vf_limit);
    }

    /* S-curve: prev1_tc's finalvel must not exceed the peak velocity reachable
     * within prev1_tc's length under jerk constraints, otherwise Ruckig cannot
     * plan from current velocity to that finalvel within prev1_tc->target */
    if (GET_TRAJ_PLANNER_TYPE() == 1) {
        double acc_prev = tcGetTangentialMaxAccel(prev1_tc);
        double jerk_prev = fmin(prev1_tc->maxjerk, emcmotStatus->jerk);
        double prev_max_end_vel = findSCurveVPeak(acc_prev, jerk_prev, prev1_tc->target);
        vs_back = fmin(vs_back, prev_max_end_vel);
    }

    //Limit tc's target velocity to avoid creating "humps" in the velocity profile
    prev1_tc->finalvel = vs_back;

    //Reduce max velocity to match sample rate
    double sample_maxvel = tc->target / (tp->cycleTime * TP_MIN_SEGMENT_CYCLES);
    tc->maxvel = fmin(tc->maxvel, sample_maxvel);

    tp_info_print(" prev1_tc-> fv = %f, tc->fv = %f\n",
            prev1_tc->finalvel, tc->finalvel);

    return TP_ERR_OK;
}


/**
 * Do "rising tide" optimization to find allowable final velocities for each queued segment.
 * Walk along the queue from the back to the front. Based on the "current"
 * segment's final velocity, calculate the previous segment's maximum allowable
 * final velocity. The depth we walk along the queue is controlled by the
 * TP_LOOKAHEAD_DEPTH constant for now. The process safely aborts early due to
 * a short queue or other conflicts.
 */
STATIC int tpRunOptimization(TP_STRUCT * const tp) {
    // Pointers to the "current", previous, and 2nd previous trajectory
    // components. Current in this context means the segment being optimized,
    // NOT the currently executing segment.

    TC_STRUCT *tc;
    TC_STRUCT *prev1_tc;

    int ind, x;
    int len = tcqLen(&tp->queue);
    //TODO make lookahead depth configurable from the INI file

    int hit_peaks = 0;
    // Flag that says we've hit at least 1 non-tangent segment
    bool hit_non_tangent = false;

    /* Starting at the 2nd to last element in the queue, work backwards towards
     * the front. We can't do anything with the very last element because its
     * length may change if a new line is added to the queue.*/

    for (x = 1; x < emcmotConfig->arcBlendOptDepth + 2; ++x) {
        tp_info_print("==== Optimization step %d ====\n",x);

        // Update the pointers to the trajectory segments in use
        ind = len-x;
        tc = tcqItem(&tp->queue, ind);
        prev1_tc = tcqItem(&tp->queue, ind-1);

        if ( !prev1_tc || !tc) {
            tp_debug_print(" Reached end of queue in optimization\n");
            return TP_ERR_OK;
        }

        // stop optimizing if we hit a non-tangent segment (final velocity
        // stays zero)
        if (prev1_tc->term_cond != TC_TERM_COND_TANGENT) {
            if (hit_non_tangent) {
                // 2 or more non-tangent segments means we're past where the optimizer can help
                tp_debug_print("Found 2nd non-tangent segment, stopping optimization\n");
                return TP_ERR_OK;
            } else  {
                tp_debug_print("Found first non-tangent segment, continuing\n");
                hit_non_tangent = true;
                continue;
            }
        }

        double progress_ratio = prev1_tc->progress / prev1_tc->target;
        // can safely decelerate to halfway point of segment from 25% of segment
        double cutoff_ratio = BLEND_DIST_FRACTION / 2.0;

        if (progress_ratio >= cutoff_ratio) {
            tp_debug_print("segment %d has moved past %f percent progress, cannot blend safely!\n",
                    ind-1, cutoff_ratio * 100.0);
            return TP_ERR_OK;
        }

        //Somewhat pedantic check for other conditions that would make blending unsafe
        if (prev1_tc->splitting || prev1_tc->blending_next) {
            tp_debug_print("segment %d is already blending, cannot optimize safely!\n",
                    ind-1);
            return TP_ERR_OK;
        }

        tp_info_print("  current term = %u, type = %u, id = %u, accel_mode = %d\n",
                tc->term_cond, tc->motion_type, tc->id, tc->accel_mode);
        tp_info_print("  prev term = %u, type = %u, id = %u, accel_mode = %d\n",
                prev1_tc->term_cond, prev1_tc->motion_type, prev1_tc->id, prev1_tc->accel_mode);

        if (tc->atspeed) {
            //Assume worst case that we have a stop at this point. This may cause a
            //slight hiccup, but the alternative is a sudden hard stop.
            tp_debug_print("Found atspeed at id %d\n",tc->id);
            tc->finalvel = 0.0;
        }

        if (!tc->finalized) {
            tp_debug_print("Segment %d, type %d not finalized, continuing\n",tc->id,tc->motion_type);
            // use worst-case final velocity that allows for up to 1/2 of a segment to be consumed.

            if(GET_TRAJ_PLANNER_TYPE() == 1)
                prev1_tc->finalvel = fmin(prev1_tc->maxvel, tpCalculateOptimizationSCurveInitialVel(tp,tc));
            else
                prev1_tc->finalvel = fmin(prev1_tc->maxvel, tpCalculateOptimizationInitialVel(tp,tc));

            // Fixes acceleration violations when last segment is not finalized, and previous segment is tangent.
            if (prev1_tc->kink_vel >=0  && prev1_tc->term_cond == TC_TERM_COND_TANGENT) {
              prev1_tc->finalvel = fmin(prev1_tc->finalvel, prev1_tc->kink_vel);
            }
            tc->finalvel = 0.0;
        } else {
            tpComputeOptimalVelocity(tp, tc, prev1_tc);
        }

        tc->active_depth = x - 2 - hit_peaks;
#ifdef TP_OPTIMIZATION_LAZY
        if (tc->optimization_state == TC_OPTIM_AT_MAX) {
            hit_peaks++;
        }
        if (hit_peaks > TP_OPTIMIZATION_CUTOFF) {
            return TP_ERR_OK;
        }
#endif

    }
    tp_debug_print("Reached optimization depth limit\n");
    return TP_ERR_OK;
}


/**
 * Check for tangency between the current segment and previous segment.
 * If the current and previous segment are tangent, then flag the previous
 * segment as tangent, and limit the current segment's velocity by the sampling
 * rate.
 */
STATIC int tpSetupTangent(TP_STRUCT const * const tp,
        TC_STRUCT * const prev_tc, TC_STRUCT * const tc) {
    if (!tc || !prev_tc) {
        tp_debug_print("missing tc or prev tc in tangent check\n");
        return TP_ERR_FAIL;
    }
    //If we have ABCUVW movement, then don't check for tangency
    if (tcRotaryMotionCheck(tc) || tcRotaryMotionCheck(prev_tc)) {
        tp_debug_print("found rotary axis motion\n");
        return TP_ERR_FAIL;
    }

    if (emcmotConfig->arcBlendOptDepth < 2) {
        tp_debug_print("Optimization depth %d too low for tangent optimization\n",
                emcmotConfig->arcBlendOptDepth);
        return TP_ERR_FAIL;
    }

    if (prev_tc->term_cond == TC_TERM_COND_STOP) {
        tp_debug_print("Found exact stop condition\n");
        return TP_ERR_FAIL;
    }

    PmCartesian prev_tan, this_tan;

    int res_endtan = tcGetEndTangentUnitVector(prev_tc, &prev_tan);
    int res_starttan = tcGetStartTangentUnitVector(tc, &this_tan);
    if (res_endtan || res_starttan) {
        tp_debug_print("Got %d and %d from tangent vector calc\n",
                res_endtan, res_starttan);
    }

    tp_debug_print("prev tangent vector: %f %f %f\n", prev_tan.x, prev_tan.y, prev_tan.z);
    tp_debug_print("this tangent vector: %f %f %f\n", this_tan.x, this_tan.y, this_tan.z);

    // Assume small angle approximation here
    const double SHARP_CORNER_DEG = 2.0;
    const double SHARP_CORNER_EPSILON = pmSq(PM_PI * ( SHARP_CORNER_DEG / 180.0));
    if (pmCartCartAntiParallel(&prev_tan, &this_tan, SHARP_CORNER_EPSILON))
    {
        tp_debug_print("Found sharp corner\n");
        tcSetTermCond(prev_tc, tc, TC_TERM_COND_STOP);
        return TP_ERR_FAIL;
    }

    // Calculate instantaneous acceleration required for change in direction
    // from v1 to v2, assuming constant speed
    double v_max1 = tcGetMaxTargetVel(prev_tc, getMaxFeedScale(prev_tc));
    double v_max2 = tcGetMaxTargetVel(tc, getMaxFeedScale(tc));
    // Note that this is a minimum since the velocity at the intersection must
    // be the slower of the two segments not to violate constraints.
    double v_max = fmin(v_max1, v_max2);
    tp_debug_print("tangent v_max = %f\n",v_max);

    // Account for acceleration past final velocity during a split cycle
    // (e.g. next segment starts accelerating again so the average velocity is higher at the end of the split cycle)
    double a_inst = v_max / tp->cycleTime + tc->maxaccel;
    // Set up worst-case final velocity
    // Compute the actual magnitude of acceleration required given the tangent directions
    // Do this by assuming that we decelerate to a stop on the previous segment,
    // and simultaneously accelerate up to the maximum speed on the next one.
    PmCartesian acc1, acc2, acc_diff;
    pmCartScalMult(&prev_tan, a_inst, &acc1);
    pmCartScalMult(&this_tan, a_inst, &acc2);
    pmCartCartSub(&acc2,&acc1,&acc_diff);

    //TODO store this in TP struct instead?
    PmCartesian acc_bound;
    tpGetMachineAccelBounds(&acc_bound);

    PmCartesian acc_scale;
    findAccelScale(&acc_diff,&acc_bound,&acc_scale);
    tp_debug_print("acc_diff: %f %f %f\n",
            acc_diff.x,
            acc_diff.y,
            acc_diff.z);
    tp_debug_print("acc_scale: %f %f %f\n",
            acc_scale.x,
            acc_scale.y,
            acc_scale.z);

    //FIXME this ratio is arbitrary, should be more easily tunable
    double acc_scale_max = pmCartAbsMax(&acc_scale);
    //KLUDGE lumping a few calculations together here
    if (prev_tc->motion_type == TC_CIRCULAR || tc->motion_type == TC_CIRCULAR) {
        acc_scale_max /= BLEND_ACC_RATIO_TANGENTIAL;
    }

    // Controls the tradeoff between reduction of final velocity, and reduction of allowed segment acceleration
    // TODO: this should ideally depend on some function of segment length and acceleration for better optimization
    const double kink_ratio = tpGetTangentKinkRatio();

    if (acc_scale_max < kink_ratio) {
        tp_debug_print(" Kink acceleration within %g, using tangent blend\n", kink_ratio);
        tcSetTermCond(prev_tc, tc, TC_TERM_COND_TANGENT);
        tcSetKinkProperties(prev_tc, tc, v_max, acc_scale_max);
        return TP_ERR_OK;
    } else {
        tcSetKinkProperties(prev_tc, tc, v_max * kink_ratio / acc_scale_max, kink_ratio);
        tp_debug_print("Kink acceleration scale %f above %f, kink vel = %f, blend arc may be faster\n",
                acc_scale_max,
                kink_ratio,
                prev_tc->kink_vel);
        // NOTE: acceleration will be reduced later if tangent blend is used
        return TP_ERR_NO_ACTION;
    }
}

static bool tpCreateBlendIfPossible(
        TP_STRUCT *tp,
        TC_STRUCT *prev_tc,
        TC_STRUCT *tc,
        TC_STRUCT *blend_tc)
{
    tp_err_t res_create = TP_ERR_FAIL;
    blend_type_t blend_requested = tpCheckBlendArcType(prev_tc, tc);

    switch (blend_requested) {
        case BLEND_LINE_LINE:
            res_create = tpCreateLineLineBlend(tp, prev_tc, tc, blend_tc);
            break;
        case BLEND_LINE_ARC:
            res_create = tpCreateLineArcBlend(tp, prev_tc, tc, blend_tc);
            break;
        case BLEND_ARC_LINE:
            res_create = tpCreateArcLineBlend(tp, prev_tc, tc, blend_tc);
            break;
        case BLEND_ARC_ARC:
            res_create = tpCreateArcArcBlend(tp, prev_tc, tc, blend_tc);
            break;
        case BLEND_NONE:
        default:
            tp_debug_print("intersection type not recognized, aborting arc\n");
            res_create = TP_ERR_FAIL;
            break;
    }

    return res_create == TP_ERR_OK;
}


/**
 * Handle creating a blend arc when a new line segment is about to enter the queue.
 * This function handles the checks, setup, and calculations for creating a new
 * blend arc. Essentially all of the blend arc functions are called through
 * here to isolate the process.
 */
STATIC __attribute__((__noinline__))
tc_blend_type_t tpHandleBlendArc(TP_STRUCT * const tp, TC_STRUCT * const tc) {

    tp_debug_print("*****************************************\n** Handle Blend Arc **\n");

    TC_STRUCT *prev_tc;
    prev_tc = tcqLast(&tp->queue);

    //If the previous segment has already started, then don't create a blend
    //arc for the next pair.
    // TODO May be able to lift this restriction if we can ensure that we leave
    // 1 timestep's worth of distance in prev_tc
    if ( !prev_tc) {
        tp_debug_print(" queue empty\n");
        return NO_BLEND;
    }
    if (prev_tc->motion_type == TC_JOINT) {
        // nothing blends with a joint interpolated segment
        tcSetTermCond(prev_tc, tc, TC_TERM_COND_STOP);
        return NO_BLEND;
    }
    if (prev_tc->progress > prev_tc->target / 2.0) {
        tp_debug_print(" prev_tc progress (%f) is too large, aborting blend arc\n", prev_tc->progress);
        return NO_BLEND;
    }

    // Check for tangency between segments and handle any errors
    // TODO possibly refactor this into a macro?
    int res_tan = tpSetupTangent(tp, prev_tc, tc);
    switch (res_tan) {
        // Abort blend arc creation in these cases
        case TP_ERR_FAIL:
            tp_debug_print(" tpSetupTangent failed, aborting blend arc\n");
        case TP_ERR_OK:
            return res_tan;
        case TP_ERR_NO_ACTION:
        default:
            //Continue with creation
            break;
    }

    TC_STRUCT blend_tc = {0};

    tc_blend_type_t blend_used = NO_BLEND;

    bool arc_blend_ok = tpCreateBlendIfPossible(tp, prev_tc, tc, &blend_tc);

    if (arc_blend_ok) {
        //Need to do this here since the length changed
        blend_used = ARC_BLEND;
        tpAddSegmentToQueue(tp, &blend_tc, false);
    } else {
        // If blend arc creation failed early on, catch it here and find the best blend
        blend_used = tpChooseBestBlend(tp, prev_tc, tc, NULL) ;
    }

    return blend_used;
}

/* it runs in joint units: the max velocity slider caps the tool as canon
   measures a straight move, along the chord between the ends: X Y Z, else
   U V W, and not at all when only the rotaries move */
STATIC void tcJointChordScale(TC_STRUCT * const tc)
{
    const PmJointLine *jl = &tc->coords.joint;
    double dx = jl->world_end.tran.x - jl->world_start.tran.x;
    double dy = jl->world_end.tran.y - jl->world_start.tran.y;
    double dz = jl->world_end.tran.z - jl->world_start.tran.z;
    double du = jl->world_end.u - jl->world_start.u;
    double dv = jl->world_end.v - jl->world_start.v;
    double dw = jl->world_end.w - jl->world_start.w;
    double chord = pmSqrt(dx * dx + dy * dy + dz * dz);

    if (chord < TP_POS_EPSILON) {
        chord = pmSqrt(du * du + dv * dv + dw * dw);
    }
    tc->vlimit_scale = chord < TP_POS_EPSILON ? 0.0 : tc->target / chord;
}

/**
 * Add a joint interpolated segment to the tc queue.
 *
 * The joints run from start to end together over a "length" that is the
 * joint space distance between them.  vel and acc are already the tightest
 * per-joint limits scaled onto that length, so no joint exceeds its own.
 * Nothing blends into or out of it: the segment before it is made to stop
 * and so is this one, since the path between the two world poses is not a
 * line and the next segment has to start from rest at world_end.
 *
 * With path_type a kinematics type it is a line on that type from
 * path_start to path_end instead, path_length long as canon measured it,
 * vel and acc canon's for it: the servo thread solves its joints with that
 * type's inverse, and start and end are where it begins and ends.
 */
int tpAddJointLine(TP_STRUCT * const tp, const double *start, const double *end,
        int num_joints, EmcPose world_end, int path_type,
        const EmcPose *path_start, const EmcPose *path_end, double path_length,
        int canon_motion_type,
        double vel, double ini_maxvel, double acc, double ini_maxjerk,
        double seconds, unsigned char enables, struct state_tag_t tag)
{
    TC_STRUCT tc = {0};
    PmJointLine *jl = &tc.coords.joint;
    TC_STRUCT *prev_tc;
    double length = 0.0;
    int i;

    if (!tp || !start || !end || num_joints <= 0 || num_joints > EMCMOT_MAX_JOINTS
        || (path_type >= 0 && (!path_start || !path_end))) {
        return TP_ERR_MISSING_INPUT;
    }
    if (tp->aborting) {
        rtapi_print_msg(RTAPI_MSG_ERR, "TP is aborting\n");
        return TP_ERR_FAIL;
    }

    tcInit(&tc, TC_JOINT, canon_motion_type, tp->cycleTime, enables, 0);
    tc.tag = tag;
    tpSetupSyncedIO(tp, &tc);
    tcSetupState(&tc, tp);
    // a joint move has no path to synchronise to a spindle along
    tc.synchronized = TC_SYNC_NONE;
    tc.uu_per_rev = 0.0;
    tcSetupMotion(&tc, vel, ini_maxvel, acc, ini_maxjerk);

    jl->num_joints = num_joints;
    for (i = 0; i < EMCMOT_MAX_JOINTS; i++) {
        jl->start[i] = (i < num_joints) ? start[i] : 0.0;
        jl->end[i] = (i < num_joints) ? end[i] : 0.0;
        length += (jl->end[i] - jl->start[i]) * (jl->end[i] - jl->start[i]);
    }
    jl->world_start = tp->goalPos;
    jl->world_end = world_end;
    jl->path_type = path_type < 0 ? -1 : path_type;
    if (path_type >= 0) {
        jl->path_start = *path_start;
        jl->path_end = *path_end;
    }
    jl->seconds = seconds;

    tc.target = path_type >= 0 ? path_length : pmSqrt(length);
    // with segments queued the start is the joints the queue is guessed to
    // end on, and the machine can end on others: the segment is kept, and
    // checked against the joints held before it runs
    if (tc.target < TP_POS_EPSILON && !tcqLen(&tp->queue)) {
        return TP_ERR_ZERO_LENGTH;
    }
    tcJointChordScale(&tc);
    tc.nominal_length = tc.target;
    tcClampVelocityByLength(&tc);
    tc.indexer_jnum = -1;
    tcSetTermCond(&tc, NULL, TC_TERM_COND_STOP);

    prev_tc = tcqLast(&tp->queue);
    if (prev_tc) {
        tcSetTermCond(prev_tc, &tc, TC_TERM_COND_STOP);
        tcFinalizeLength(prev_tc);
    }

    int retval = tpAddSegmentToQueue(tp, &tc, true);
    if (retval == TP_ERR_OK) {
        for (i = 0; i < EMCMOT_MAX_JOINTS; i++) { tp->queue_end_joints[i] = jl->end[i]; }
        tp->queue_end_joints_valid = 1;
        tp->joint_segments_queued++;
    }
    tpRunOptimization(tp);
    return retval;
}

//TODO final setup steps as separate functions
//
/**
 * Add a straight line to the tc queue.
 * end of the previous move to the new end specified here at the
 * currently-active accel and vel settings from the tp struct.
 */

int tpAddLine(TP_STRUCT * const tp, EmcPose end, int canon_motion_type,
            double vel, double ini_maxvel, double acc, double ini_maxjerk,
            double vlimit_scale, const double *warp, const double *steer,
            unsigned char enables, char atspeed, int indexer_jnum,
            struct state_tag_t tag)
{
    if (tpErrorCheck(tp) < 0) {
        return TP_ERR_FAIL;
    }
    tp_info_print("== AddLine ==\n");

    // Initialize new tc struct for the line segment
    TC_STRUCT tc = {0};
    tcInit(&tc,
            TC_LINEAR,
            canon_motion_type,
            tp->cycleTime,
            enables,
            atspeed);
    tc.tag = tag;

    // Setup any synced IO for this move
    tpSetupSyncedIO(tp, &tc);

    // Copy over state data from the trajectory planner
    tcSetupState(&tc, tp);

    // Copy in motion parameters
    tcSetupMotion(&tc,
            vel,
            ini_maxvel,
            acc,
            ini_maxjerk);
    tc.vlimit_scale = vlimit_scale;
    // Setup line geometry
    tp->queue_end_joints_valid = 0;
    pmLine9Init(&tc.coords.line,
            &tp->goalPos,
            &end);
    tc.target = pmLine9Target(&tc.coords.line);
    if (tc.target < TP_POS_EPSILON) {
        rtapi_print_msg(RTAPI_MSG_DBG,"failed to create line id %d, zero-length segment\n",tp->nextId);
        return TP_ERR_ZERO_LENGTH;
    }
    // not on a spindle synchronized move, whose progress follows the spindle
    if (warp && warp[2] > 0.0 && warp[1] > warp[0] && tc.synchronized == TC_SYNC_NONE
            && warp[0] > -0.5 * PM_PI && warp[1] < 0.5 * PM_PI) {
        tc.warp_from = warp[0];
        tc.warp_to = warp[1];
        tc.warp_stretch = warp[2];
        tc.target *= warp[2];
    }
    // steered through a pole: the joints, their start, their end
    if (steer && tc.synchronized == TC_SYNC_NONE && tc.warp_stretch <= 0.0) {
        int i;
        for (i = 0; i < EMCMOT_STEER_JOINTS; i++) {
            int joint = (int)steer[i];
            if (joint < 0 || joint >= EMCMOT_MAX_JOINTS) { break; }
            tc.steer_joint[i] = joint;
            tc.steer_from[i] = steer[EMCMOT_STEER_JOINTS + i];
            tc.steer_to[i] = steer[2 * EMCMOT_STEER_JOINTS + i];
            tc.steer_n = i + 1;
        }
    }
    tc.nominal_length = tc.target;
    tcClampVelocityByLength(&tc);

    // For linear move, set joint corresponding to a locking indexer axis
    tc.indexer_jnum = indexer_jnum;

    //TODO refactor this into its own function
    TC_STRUCT *prev_tc;
    prev_tc = tcqLast(&tp->queue);
    handleModeChange(prev_tc, &tc);
    if (!tpRunOn(prev_tc, &tc)) {
        tpStopAtWarp(prev_tc, &tc);
        if (emcmotConfig->arcBlendEnable){
            tpHandleBlendArc(tp, &tc);
        }
    }
    tcFinalizeLength(prev_tc);
    tcFlagEarlyStop(prev_tc, &tc);

    int retval = tpAddSegmentToQueue(tp, &tc, true);
    //Run speed optimization (will abort safely if there are no tangent segments)
    tpRunOptimization(tp);

    return retval;
}


/**
 * Adds a circular (circle, arc, helix) move from the end of the
 * last move to this new position.
 *
 * @param end is the xyz/abc point of the destination.
 *
 * see pmCircleInit for further details on how arcs are specified. Note that
 * degenerate arcs/circles are not allowed. We are guaranteed to have a move in
 * xyz so the target is always the circle/arc/helical length.
 */
int tpAddCircle(TP_STRUCT * const tp,
        EmcPose end,
        PmCartesian center,
        PmCartesian normal,
        int turn,
        int canon_motion_type,
        double vel,
        double ini_maxvel,
        double acc,
        double ini_maxjerk,
        double vlimit_scale,
        unsigned char enables,
        char atspeed,
        struct state_tag_t tag)
{
    if (tpErrorCheck(tp)<0) {
        return TP_ERR_FAIL;
    }

    tp_info_print("== AddCircle ==\n");
    tp_debug_print("ini_maxvel = %f\n",ini_maxvel);

    TC_STRUCT tc = {0};

    tcInit(&tc,
            TC_CIRCULAR,
            canon_motion_type,
            tp->cycleTime,
            enables,
            atspeed);
    tp->queue_end_joints_valid = 0;
    tc.tag = tag;
    // Setup any synced IO for this move
    tpSetupSyncedIO(tp, &tc);

    // Copy over state data from the trajectory planner
    tcSetupState(&tc, tp);

    // Setup circle geometry
    int res_init = pmCircle9Init(&tc.coords.circle,
            &tp->goalPos,
            &end,
            &center,
            &normal,
            turn);

    if (res_init) return res_init;

    // Update tc target with existing circular segment
    tc.target = pmCircle9Target(&tc.coords.circle);
    if (tc.target < TP_POS_EPSILON) {
        return TP_ERR_ZERO_LENGTH;
    }
    tp_debug_print("tc.target = %f\n",tc.target);
    tc.nominal_length = tc.target;

    // Copy in motion parameters
    tcSetupMotion(&tc,
            vel,
            ini_maxvel,
            acc,
            ini_maxjerk);
    tc.vlimit_scale = vlimit_scale;

    //Reduce max velocity to match sample rate
    tcClampVelocityByLength(&tc);

    // Apply acceleration and jerk limits for circular motion
    tcUpdateArcLimits(&tc);

    TC_STRUCT *prev_tc;
    prev_tc = tcqLast(&tp->queue);

    handleModeChange(prev_tc, &tc);
    tpStopAtWarp(prev_tc, &tc);
    if (emcmotConfig->arcBlendEnable){
        tpHandleBlendArc(tp, &tc);
        findSpiralArcLengthFit(&tc.coords.circle.xyz, &tc.coords.circle.fit);
    }
    tcFinalizeLength(prev_tc);
    tcFlagEarlyStop(prev_tc, &tc);

    int retval = tpAddSegmentToQueue(tp, &tc, true);

    tpRunOptimization(tp);
    return retval;
}


/**
 * Adjusts blend velocity and acceleration to safe limits.
 * If we are blending between tc and nexttc, then we need to figure out what a
 * safe blend velocity is based on the known trajectory parameters. This
 * function updates the TC_STRUCT data with a safe blend velocity.
 *
 * @note This function will compute the parabolic blend start / end velocities
 * regardless of the current terminal condition (useful for planning).
 */
STATIC int tpComputeBlendVelocity(
        TC_STRUCT const *tc,
        TC_STRUCT const *nexttc,
        double target_vel_this,
        double target_vel_next,
        double *v_blend_this,
        double *v_blend_next,
        double *v_blend_net)
{
    /* Pre-checks for valid pointers */
    if (!nexttc || !tc || !v_blend_this || !v_blend_next ) {
        return TP_ERR_FAIL;
    }

    double acc_this = tcGetTangentialMaxAccel(tc);
    double acc_next = tcGetTangentialMaxAccel(nexttc);

    double v_reachable_this = fmin(tpCalculateTriangleVel(tc), target_vel_this);
    double v_reachable_next = fmin(tpCalculateTriangleVel(nexttc), target_vel_next);

    /* Compute the maximum allowed blend time for each segment.
     * This corresponds to the minimum acceleration that will just barely reach
     * max velocity as we are 1/2 done the segment.
     */

    double t_max_this = tc->target / v_reachable_this;
    double t_max_next = nexttc->target / v_reachable_next;
    double t_max_reachable = fmin(t_max_this, t_max_next);

    // How long the blend phase would be at maximum acceleration
    double t_min_blend_this = v_reachable_this / acc_this;
    double t_min_blend_next = v_reachable_next / acc_next;

    double t_max_blend = fmax(t_min_blend_this, t_min_blend_next);
    // The longest blend time we can get that's still within the 1/2 segment restriction
    double t_blend = fmin(t_max_reachable, t_max_blend);

    // Now, use this blend time to find the best acceleration / velocity for each segment
    *v_blend_this = fmin(v_reachable_this, t_blend * acc_this);
    *v_blend_next = fmin(v_reachable_next, t_blend * acc_next);

    double theta;

    PmCartesian v1, v2;

    tcGetEndAccelUnitVector(tc, &v1);
    tcGetStartAccelUnitVector(nexttc, &v2);
    findIntersectionAngle(&v1, &v2, &theta);

    double cos_theta = cos(theta);

    if (tc->tolerance > 0) {
        /* see diagram blend.fig.  T (blend tolerance) is given, theta
         * is calculated from dot(s1, s2)
         *
         * blend criteria: we are decelerating at the end of segment s1
         * and we pass distance d from the end.
         * find the corresponding velocity v when passing d.
         *
         * in the drawing note d = 2T/cos(theta)
         *
         * when v1 is decelerating at a to stop, v = at, t = v/a
         * so required d = .5 a (v/a)^2
         *
         * equate the two expressions for d and solve for v
         */
        double tblend_vel;
        /* Minimum value of cos(theta) to prevent numerical instability */
        const double min_cos_theta = cos(PM_PI / 2.0 - TP_MIN_ARC_ANGLE);
        if (cos_theta > min_cos_theta) {
            tblend_vel = 2.0 * pmSqrt(acc_this * tc->tolerance / cos_theta);
            *v_blend_this = fmin(*v_blend_this, tblend_vel);
            *v_blend_next = fmin(*v_blend_next, tblend_vel);
        }
    }
    if (v_blend_net) {
        /*
         * Find net velocity in the direction tangent to the blend.
         * When theta ~ 0, net velocity in tangent direction is very small.
         * When the segments are nearly tangent (theta ~ pi/2), the blend
         * velocity is almost entirely in the tangent direction.
         */
        *v_blend_net = sin(theta) * (*v_blend_this + *v_blend_next) / 2.0;
    }

    return TP_ERR_OK;
}

/**
 * Adjusts blend velocity and acceleration to safe limits.
 * If we are blending between tc and nexttc, then we need to figure out what a
 * safe blend velocity is based on the known trajectory parameters. This
 * function updates the TC_STRUCT data with a safe blend velocity.
 *
 * @note This function will compute the parabolic blend start / end velocities
 * regardless of the current terminal condition (useful for planning).
 */
STATIC int tpComputeBlendSCurveVelocity(
        TC_STRUCT const *tc,
        TC_STRUCT const *nexttc,
        double target_vel_this,
        double target_vel_next,
        double *v_blend_this,
        double *v_blend_next,
        double *v_blend_net)
{
    /* Pre-checks for valid pointers */
    if (!nexttc || !tc || !v_blend_this || !v_blend_next ) {
        return TP_ERR_FAIL;
    }

    double acc_this = tcGetTangentialMaxAccel(tc);
    double acc_next = tcGetTangentialMaxAccel(nexttc);

    double v_reachable_this = fmin(tpCalculateSCurveVel(tc), target_vel_this);
    double v_reachable_next = fmin(tpCalculateSCurveVel(nexttc), target_vel_next);

    //double maxjerk = tc->maxjerk;
    double maxjerk = fmin(tc->maxjerk, emcmotStatus->jerk);
    /* Compute the maximum allowed blend time for each segment.
     * This corresponds to the minimum acceleration that will just barely reach
     * max velocity as we are 1/2 done the segment.
     */

    double t_max_this = tc->target / v_reachable_this;
    double t_max_next = nexttc->target / v_reachable_next;
    double t_max_reachable = fmin(t_max_this, t_max_next);

    // How long the blend phase would be at maximum acceleration
    double t_min_blend_this;
    double t_min_blend_next;
    double t1_this, t2_this;
    double t1_next, t2_next;
    t_min_blend_this = calcDecelerateTimes(v_reachable_this, acc_this, emcmotStatus->jerk, &t1_this, &t2_this);
    t_min_blend_next = calcDecelerateTimes(v_reachable_next, acc_next, emcmotStatus->jerk, &t1_next, &t2_next);


    double t_max_blend = fmax(t_min_blend_this, t_min_blend_next);
    // The longest blend time we can get that's still within the 1/2 segment restriction
    double t_blend = fmin(t_max_reachable, t_max_blend);

    // Now, use this blend time to find the best acceleration / velocity for each segment
    // For S-curve, we need to use calcSCurveSpeedWithT instead of simple t * acc
    // calcSCurveSpeedWithT calculates the speed achievable in time T using S-curve acceleration
    double v_blend_from_time_this = calcSCurveSpeedWithT(acc_this, maxjerk, t_blend);
    double v_blend_from_time_next = calcSCurveSpeedWithT(acc_next, maxjerk, t_blend);
    *v_blend_this = fmin(v_reachable_this, v_blend_from_time_this);
    *v_blend_next = fmin(v_reachable_next, v_blend_from_time_next);

    double theta;

    PmCartesian v1, v2;

    tcGetEndAccelUnitVector(tc, &v1);
    tcGetStartAccelUnitVector(nexttc, &v2);
    findIntersectionAngle(&v1, &v2, &theta);

    double cos_theta = cos(theta);

    if (tc->tolerance > 0) {
        /* see diagram blend.fig.  T (blend tolerance) is given, theta
         * is calculated from dot(s1, s2)
         *
         * blend criteria: we are decelerating at the end of segment s1
         * and we pass distance d from the end.
         * find the corresponding velocity v when passing d.
         *
         * in the drawing note d = 2T/cos(theta)
         *
         * when v1 is decelerating at a to stop, v = at, t = v/a
         * so required d = .5 a (v/a)^2
         *
         * equate the two expressions for d and solve for v
         */
        double tblend_vel;
        /* Minimum value of cos(theta) to prevent numerical instability */
        const double min_cos_theta = cos(PM_PI / 2.0 - TP_MIN_ARC_ANGLE);
        if (cos_theta > min_cos_theta && maxjerk > 0.0) {
            /* For S-curve, the distance d = 2T/cos(theta) where T is tolerance.
             * For S-curve deceleration from velocity v to 0:
             * - Distance s = (1/6) * J * T1^3 (for triangle case, no S2 segment)
             *   where T1 = sqrt(v/J), so s = (1/6) * v^(3/2) / sqrt(J)
             * - Solving for v: v = (6 * s * sqrt(J))^(2/3)
             *
             * Using the triangle case formula as an approximation (lower bound).
             */
            double d = 2.0 * tc->tolerance / cos_theta;
            tblend_vel = pow(6.0 * d * pmSqrt(maxjerk), 2.0 / 3.0);
            *v_blend_this = fmin(*v_blend_this, tblend_vel);
            *v_blend_next = fmin(*v_blend_next, tblend_vel);
        }
    }
    if (v_blend_net) {
        /*
         * Find net velocity in the direction tangent to the blend.
         * When theta ~ 0, net velocity in tangent direction is very small.
         * When the segments are nearly tangent (theta ~ pi/2), the blend
         * velocity is almost entirely in the tangent direction.
         */
        *v_blend_net = sin(theta) * (*v_blend_this + *v_blend_next) / 2.0;
    }

    return TP_ERR_OK;
}

STATIC double estimateParabolicBlendPerformance(
        TP_STRUCT const *tp,
        TC_STRUCT const *tc,
        TC_STRUCT const *nexttc)
{
    double v_this = 0.0, v_next = 0.0;

    // Use maximum possible target velocity to get best-case performance
    double target_vel_this = tpGetMaxTargetVel(tp, tc);
    double target_vel_next = tpGetMaxTargetVel(tp, nexttc);

    double v_net = 0.0;
    if(GET_TRAJ_PLANNER_TYPE() == 1)
        tpComputeBlendSCurveVelocity(tc, nexttc, target_vel_this, target_vel_next, &v_this, &v_next, &v_net);
    else
        tpComputeBlendVelocity(tc, nexttc, target_vel_this, target_vel_next, &v_this, &v_next, &v_net);

    return v_net;
}



/**
 * Calculate distance update from velocity and acceleration.
 */
STATIC int tcUpdateDistFromAccel(TC_STRUCT * const tc, double acc, double vel_desired, int reverse_run)
{
    // If the resulting velocity is less than zero, than we're done. This
    // causes a small overshoot, but in practice it is very small.
    //double v_next = tc->currentvel + acc * tc->cycle_time;
    double v_next;
    int planner_type = GET_TRAJ_PLANNER_TYPE();
    if(planner_type == 1) planner_type = 0; // if is 1, and inside here. it's means the jerk less than 1

    v_next = tc->currentvel + acc * tc->cycle_time;
    // update position in this tc using trapezoidal integration
    // Note that progress can be greater than the target after this step.
    //if (v_next < 0.0) {
    if (planner_type == 0 && v_next < 0.0) {
        v_next = 0.0;
        //KLUDGE: the trapezoidal planner undershoots by half a cycle time, so
        //forcing the endpoint here is necessary. However, velocity undershoot
        //also occurs during pausing and stopping, which can happen far from
        //the end. If we could "cruise" to the endpoint within a cycle at our
        //current speed, then assume that we want to be at the end.
        if (tcGetDistanceToGo(tc,reverse_run) < (tc->currentvel *  tc->cycle_time)) {
            tc->progress = tcGetTarget(tc,reverse_run);
        }
    } else {
        double displacement = (v_next + tc->currentvel) * 0.5 * tc->cycle_time;
        // Account for reverse run (flip sign if need be)
        double disp_sign = reverse_run ? -1 : 1;
        if(planner_type == 0)
            tc->progress += (disp_sign * displacement);

        //Progress has to be within the allowable range
        tc->progress = bisaturate(tc->progress, tcGetTarget(tc, TC_DIR_FORWARD), tcGetTarget(tc, TC_DIR_REVERSE));
    }
    // Calculate jerk as rate of change of acceleration (for trapezoidal, this is high)
    double jerk = 0.0;
    if (tc->cycle_time > TP_TIME_EPSILON) {
        jerk = (acc - tc->currentacc) / tc->cycle_time;
    }

    if(planner_type == 0){
    tc->currentvel = v_next;
    tc->currentacc = acc;
    tc->currentjerk = jerk;

    // Check if we can make the desired velocity
    tc->on_final_decel = (fabs(vel_desired - tc->currentvel) < TP_VEL_EPSILON) && (acc < 0.0);
    }else{
        // Check if we can make the desired velocity
        tc->on_final_decel = (fabs(vel_desired - tc->currentvel) < TP_VEL_EPSILON) && (acc <= 0.0);
        tc->currentvel = v_next;
        tc->currentacc = acc;
        tc->currentjerk = jerk;
    }
    return TP_ERR_OK;
}

STATIC void tpDebugCycleInfo(TP_STRUCT const * const tp, TC_STRUCT const * const tc, TC_STRUCT const * const nexttc, double acc) {
#ifdef TC_DEBUG
    // Find maximum allowed velocity from feed and machine limits
    double tc_target_vel = tpGetRealTargetVel(tp, tc);
    // Store a copy of final velocity
    double tc_finalvel = tpGetRealFinalVel(tp, tc, nexttc);

    /* Debug Output */
    tc_debug_print("tc state: vr = %f, vf = %f, maxvel = %f\n",
            tc_target_vel, tc_finalvel, tc->maxvel);
    tc_debug_print("          currentvel = %f, fs = %f, tc = %f, term = %d\n",
            tc->currentvel, tpGetFeedScale(tp,tc), tc->cycle_time, tc->term_cond);
    tc_debug_print("          acc = %f, T = %f, DTG = %.12g\n", acc,
            tcGetTarget(tc,tp->reverse_run), tcGetDistanceToGo(tc,tp->reverse_run));
    tc_debug_print("          reverse_run = %d\n", tp->reverse_run);
    tc_debug_print("          motion type %d\n", tc->motion_type);

    if (tc->on_final_decel) {
        rtapi_print(" on final decel\n");
    }
#else
    (void)tp;
    (void)tc;
    (void)nexttc;
    (void)acc;
#endif
}

/**
 * Compute updated position and velocity for a timestep based on a trapezoidal
 * motion profile.
 * @param tc trajectory segment being processed.
 *
 * Creates the trapezoidal velocity profile based on the segment's velocity and
 * acceleration limits. The formula has been tweaked slightly to allow a
 * non-zero velocity at the instant the target is reached.
 */
void tpCalculateTrapezoidalAccel(TP_STRUCT const * const tp, TC_STRUCT * const tc, TC_STRUCT const * const nexttc,
        double * const acc, double * const vel_desired, int in_overlap)
{
    tc_debug_print("using trapezoidal acceleration\n");

    // Find maximum allowed velocity from feed and machine limits
    double tc_target_vel = tpGetRealTargetVel(tp, tc);
    // Store a copy of final velocity
    double tc_finalvel = tpGetRealFinalVel(tp, tc, nexttc);

#ifdef TP_PEDANTIC
    if (tc_finalvel > 0.0 && tc->term_cond != TC_TERM_COND_TANGENT) {
        rtapi_print_msg(RTAPI_MSG_ERR, "Final velocity of %f with non-tangent segment!\n",tc_finalvel);
        tc_finalvel = 0.0;
    }
#endif

    /* Calculations for desired velocity based on trapezoidal profile */
    double dx = tcGetDistanceToGo(tc, tp->reverse_run);
    double maxaccel = tcGetCycleMaxAccel(tc, in_overlap);

    double discr_term1 = pmSq(tc_finalvel);
    double discr_term2 = maxaccel * (2.0 * dx - tc->currentvel * tc->cycle_time);
    double tmp_adt = maxaccel * tc->cycle_time * 0.5;
    double discr_term3 = pmSq(tmp_adt);

    double discr = discr_term1 + discr_term2 + discr_term3;

    // Discriminant is a little more complicated with final velocity term. If
    // discriminant < 0, we've overshot (or are about to). Do the best we can
    // in this situation
#ifdef TP_PEDANTIC
    if (discr < 0.0) {
        rtapi_print_msg(RTAPI_MSG_ERR,
                "discriminant %f < 0 in velocity calculation!\n", discr);
    }
#endif
    //Start with -B/2 portion of quadratic formula
    double maxnewvel = -tmp_adt;

    //If the discriminant term brings our velocity above zero, add it to the total
    //We can ignore the calculation otherwise because negative velocities are clipped to zero
    if (discr > discr_term3) {
        maxnewvel += pmSqrt(discr);
    }

    // Find bounded new velocity based on target velocity
    // Note that we use a separate variable later to check if we're on final decel
    double newvel = saturate(maxnewvel, tc_target_vel);

    // Calculate acceleration needed to reach newvel, bounded by machine maximum
    double dt = fmax(tc->cycle_time, TP_TIME_EPSILON);
    double maxnewaccel = (newvel - tc->currentvel) / dt;
    *acc = saturate(maxnewaccel, maxaccel);
    *vel_desired = maxnewvel;
}

/**
 * Calculate "ramp" acceleration for a cycle.
 */
STATIC int tpCalculateRampAccel(TP_STRUCT const * const tp,
        TC_STRUCT * const tc,
        TC_STRUCT const * const nexttc,
        double * const acc,
        double * const vel_desired,
        int in_overlap)
{
    tc_debug_print("using ramped acceleration\n");
    // displacement remaining in this segment
    double dx = tcGetDistanceToGo(tc, tp->reverse_run);

    if (!tc->blending_next) {
        tc->vel_at_blend_start = tc->currentvel;
    }

    double vel_final = tpGetRealFinalVel(tp, tc, nexttc);

    /* Check if the final velocity is too low to properly ramp up.*/
    if (vel_final < TP_VEL_EPSILON) {
        tp_debug_print(" vel_final %f too low for velocity ramping\n", vel_final);
        return TP_ERR_FAIL;
    }

    double vel_avg = (tc->currentvel + vel_final) / 2.0;

    // Calculate time remaining in this segment assuming constant acceleration
    double dt = 1e-16;
    if (vel_avg > TP_VEL_EPSILON) {
        dt = fmax( dx / vel_avg, 1e-16);
    }

    // Calculate velocity change between final and current velocity
    double dv = vel_final - tc->currentvel;

    // Estimate constant acceleration required
    double acc_final = dv / dt;

    // Saturate estimated acceleration against maximum allowed by segment
    double acc_max = tcGetCycleMaxAccel(tc, in_overlap);

    // Output acceleration and velocity for position update
    *acc = saturate(acc_final, acc_max);
    *vel_desired = vel_final;

    return TP_ERR_OK;
}

/**
 * Calculate distance update from velocity and acceleration.
 */
STATIC int tcUpdateDistFromSCurveAccel(TC_STRUCT *const tc, double acc, double jerk, double vel_desired, double perror __attribute__((unused)), int reverse_run, int dec, double req_pos_value)
{
    double v_next = vel_desired;

    // Handle negative velocity: only force to 0 when near endpoint (numerical error)
    // If there is remaining distance, motion is still in progress
    if (v_next < 0.0) {
        double dx = tcGetDistanceToGo(tc, reverse_run);
        if (dx < TP_POS_EPSILON) {
            if (dx < (tc->currentvel * tc->cycle_time)) {
                tc->progress = tcGetTarget(tc, reverse_run);
            }
        }
    } else {
        double disp_sign = reverse_run ? -1 : 1;

        // If req_pos provided, use Ruckig's exact position directly
        // Otherwise use trapezoidal integration (fallback method)
        if (req_pos_value >= 0.0) {
            // Use Ruckig-computed exact position
            tc->progress = req_pos_value;
            double displacement = req_pos_value - (tc->progress - (tc->currentvel + v_next) * tc->cycle_time / 2.0 * disp_sign);
            tc->last_move_length = fabs(displacement);
        } else {
            // Use trapezoidal integration for displacement
            double displacement = (tc->currentvel + v_next) * tc->cycle_time / 2.0;

            tc->last_move_length = displacement;
            tc->progress += (disp_sign * displacement);
        }

        // Progress has to be within the allowable range
        tc->progress = bisaturate(tc->progress, tcGetTarget(tc, TC_DIR_FORWARD), tcGetTarget(tc, TC_DIR_REVERSE));
    }

    tc->currentvel = v_next;
    tc->currentacc = acc;
    tc->currentjerk = jerk;
    tc->on_final_decel = dec;

    return TP_ERR_OK;
}


/**
 * Compute updated position and velocity for a timestep based on a s-curve
 * motion profile.
 * @param tc trajectory segment being processed.
 *
 * Creates the s-curve velocity profile based on the segment's velocity and
 * acceleration limits. The formula has been tweaked slightly to allow a
 * non-zero velocity at the instant the target is reached.
 */
/**
 * Distance of a jerk limited change between two speeds, from and to zero
 * acceleration. The profile is symmetric, so it is the mean speed times
 * its time.
 */
static double scurveSpeedChangeDist(double v0, double v1, double maxaccel, double maxjerk)
{
    double dv = fabs(v1 - v0);
    double t = dv * maxjerk <= maxaccel * maxaccel ?
        2.0 * sqrt(dv / maxjerk) : dv / maxaccel + maxaccel / maxjerk;
    return 0.5 * (v0 + v1) * t;
}

int tpCalculateSCurveAccel(TP_STRUCT const * const tp, TC_STRUCT * const tc, TC_STRUCT const * const nexttc,
        double * const acc, double * const jerk, double * const vel_desired, double * const pos_error, int blend, double * const req_pos,
        int in_overlap)
{
    tc_debug_print("using s-curve acceleration with Ruckig\n");

    double maxjerk = fmin(tc->maxjerk, emcmotStatus->jerk);
    if(maxjerk <= 1){
        maxjerk = 1;
        /* This fires EVERY CYCLE for segments with no usable jerk limit (e.g. a
         * rotary-only move when [AXIS_A/B/C]MAX_JERK is unset, found via G43.4
         * TCP testing on a stock sim). The fallback below is graceful
         * (trapezoidal for the segment), so warn ONCE instead of storming the
         * log at servo rate. */
        static int scurve_jerk_warned = 0;
        if (!scurve_jerk_warned) {
            scurve_jerk_warned = 1;
            rtapi_print_msg(RTAPI_MSG_ERR,
                "S-curve: segment max jerk < 1 (unset [AXIS_*]MAX_JERK or [TRAJ]MAX_LINEAR_JERK?) - "
                "trapezoidal fallback used for such segments (reported once)\n");
        }
        return TP_SCURVE_ACCEL_ERROR;
    }

    // Find maximum allowed velocity from feed and machine limits
    double tc_target_vel = tpGetRealTargetVel(tp, tc);
    // Store a copy of final velocity
    double tc_finalvel = tpGetRealFinalVel(tp, tc, nexttc);

    double dx = tcGetDistanceToGo(tc, tp->reverse_run);
    double maxaccel = tcGetCycleMaxAccel(tc, in_overlap);

    *pos_error = 0;
    if(!blend && tc->cycle_time < TP_TIME_EPSILON){
        *acc = tc->currentacc;
        *vel_desired = tc->currentvel;
        *jerk = tc->currentjerk;
        return TP_SCURVE_ACCEL_ACCEL;
    }

    // Check pause/abort state
    bool is_pausing = tp->pausing && (tc->synchronized == TC_SYNC_NONE || tc->synchronized == TC_SYNC_VELOCITY);
    bool is_aborting = tp->aborting;

    // Check if feed_override = 0 (not pause/abort, but velocity limited to 0)
    bool use_velocity_control = (is_pausing || is_aborting ||
                                   emcmotStatus->net_feed_scale <= TP_VEL_EPSILON);
    // Normal operation parameters
    double effective_max_vel = tc_target_vel;
    double effective_target_vel = tc_finalvel;
    // speed the velocity control slows to: a stop, or the max velocity below
    double velocity_control_target = 0.0;

    /* Above the max velocity, after the feed override was lowered: Ruckig
     * position control first brakes into the velocity limit at full jerk,
     * arriving there still decelerating, and then has to undershoot and
     * come back up. Over the rest of a short segment that takes going
     * backwards, which min velocity 0 forbids, so the planning fails and
     * the old trajectory runs on at the old speed to the end of the
     * segment. Velocity control slows to the max velocity with zero
     * acceleration instead; position control takes over from there.
     *
     * That is where slowing down to the final velocity fits in most of the
     * distance left, so that position control can still reach it after.
     * Where it does not, slowing down to the final velocity as fast as
     * possible is the best there is: position control would fail and run
     * the old trajectory on (or, right after velocity control, there is
     * none and the segment falls back to a trapezoidal profile). */
    if (!use_velocity_control && tc->currentvel > effective_max_vel + TP_VEL_EPSILON) {
        double v_end = fmin(effective_target_vel, effective_max_vel);
        // speeding up still: the speed and distance it takes to stop that
        double a_up = fmax(tc->currentacc, 0.0);
        double t_up = a_up / maxjerk;
        double v_top = tc->currentvel + 0.5 * a_up * t_up;
        double d_up = t_up * (tc->currentvel + a_up * t_up / 3.0);
        use_velocity_control = true;
        if (d_up + scurveSpeedChangeDist(v_top, v_end, maxaccel, maxjerk) <= 0.8 * dx) {
            velocity_control_target = effective_max_vel;
        } else {
            velocity_control_target = v_end;
        }
    }

    // ========== Ruckig trajectory planning ==========

    // Check if planner needs to be created or replanned
    if (!tc->ruckig_planner) {
        // Borrow a Ruckig planner from the preallocated pool (no RT-cycle alloc)
        tc->ruckig_planner = ruckig_pool_acquire(tc->cycle_time);
        if (!tc->ruckig_planner) {
            // Same rate-limit as the plan-failure paths below: the pool is
            // retried every servo cycle for as long as it stays exhausted.
            if (!tc->ruckig_fail_logged_pool) {
                tc->ruckig_fail_logged_pool = 1;
                rtapi_print_msg(RTAPI_MSG_ERR,
                    "tpCalculateSCurveAccel: failed to acquire a Ruckig planner from the pool"
                    " (segment %d, reported once)\n", tc->id);
            }
            return TP_SCURVE_ACCEL_ERROR;
        }
        tc->ruckig_planned = 0;
        tc->ruckig_trajectory_time = 0.0;
        tc->ruckig_last_maxaccel = 0.0;
        tc->ruckig_last_maxjerk = 0.0;
        tc->ruckig_last_target_vel = 0.0;
        tc->ruckig_last_final_vel = 0.0;
        tc->ruckig_last_target_pos = 0.0;
        tc->ruckig_last_use_velocity_control = 0;
        tc->ruckig_last_req_pos = 0.0;
        tc->ruckig_last_feed_override = 0.0;
    }

    // Check if parameters have changed (use small tolerance for float comparison)
    const double PARAM_EPSILON = 1e-8;
    int need_replan = 0;

    if (use_velocity_control) {
        // Check if control mode changed (priority check: mode switch requires replanning)
        if (tc->ruckig_planned && tc->ruckig_last_use_velocity_control != 1) {
            // Switching from position to velocity control mode, must replan
            need_replan = 1;
            tc_debug_print("tpCalculateSCurveAccel: control mode changed from position to velocity, replanning\n");
            rtapi_print_msg(RTAPI_MSG_DBG, "tpCalculateSCurveAccel: mode switch detected: last_mode=%d, current_mode=velocity\n",
                            tc->ruckig_last_use_velocity_control);
            ruckig_reset(tc->ruckig_planner);
            tc->ruckig_planned = 0;
        } else if (!tc->ruckig_planned) {
            need_replan = 1;
        } else {
            // Check key parameters (velocity control mode: only check velocity/accel params)
            int param_changed = (fabs(tc->ruckig_last_maxaccel - maxaccel) > PARAM_EPSILON ||
                                fabs(tc->ruckig_last_maxjerk - maxjerk) > PARAM_EPSILON ||
                                fabs(tc->ruckig_last_final_vel - velocity_control_target) > PARAM_EPSILON);

            if (param_changed) {
                need_replan = 1;
            }
        }

        // Replan using velocity control mode
        if (need_replan) {
            double replan_vel = tc->currentvel;
            double replan_acc = tc->currentacc;

            int plan_result = ruckig_plan_velocity(tc->ruckig_planner,
                                                  replan_vel,    // current velocity
                                                  replan_acc,    // current acceleration
                                                  velocity_control_target, // target velocity
                                                  0.0,           // target acceleration
                                                  0.0,           // min velocity (unidirectional)
                                                  maxaccel,      // max acceleration
                                                  maxjerk);      // max jerk

            if (plan_result != 0) {
                // Guarded exactly like the position-control paths below: both
                // branches are re-entered every servo cycle while the segment
                // keeps failing (the caller reverts to trapezoidal for that
                // cycle only, then calls back in). Each site has its own flag,
                // cleared by tcInit on every new segment, so each distinct
                // failure mode still logs once per segment.
                if (tc->ruckig_planned) {
                    if (!tc->ruckig_fail_logged_vel_replan) {
                        tc->ruckig_fail_logged_vel_replan = 1;
                        rtapi_print_msg(RTAPI_MSG_WARN,
                            "tpCalculateSCurveAccel: Ruckig velocity control replanning failed,"
                            " using previous trajectory (segment %d, reported once)\n", tc->id);
                    }
                } else {
                    if (!tc->ruckig_fail_logged_vel_first) {
                        tc->ruckig_fail_logged_vel_first = 1;
                        rtapi_print_msg(RTAPI_MSG_WARN,
                            "tpCalculateSCurveAccel: Ruckig velocity control planning failed"
                            " with result %d, falling back to tp 0 (segment %d, reported once)\n",
                            plan_result, tc->id);
                    }
                    return TP_SCURVE_ACCEL_ERROR;
                }
            } else {
                tc->ruckig_planned = 1;
                tc->ruckig_trajectory_time = 0.0;
                tc->ruckig_last_maxaccel = maxaccel;
                tc->ruckig_last_maxjerk = maxjerk;
                tc->ruckig_last_target_vel = 0.0;
                tc->ruckig_last_final_vel = velocity_control_target;
                tc->ruckig_last_target_pos = 0.0;
                tc->ruckig_last_use_velocity_control = 1;
                tc->ruckig_last_req_pos = 0.0;
                tc->ruckig_last_feed_override = emcmotStatus->net_feed_scale;
            }
        }
    } else {
        // Position control mode: needs target position
        double current_pos = tc->progress;
        double target_pos = current_pos + dx;

        // Check if control mode changed
        if (tc->ruckig_planned && tc->ruckig_last_use_velocity_control != 0) {
            // Switching from velocity to position control mode, must replan
            need_replan = 1;
            rtapi_print_msg(RTAPI_MSG_DBG, "tpCalculateSCurveAccel: mode switch detected: last_mode=%d, current_mode=position\n",
                            tc->ruckig_last_use_velocity_control);
            ruckig_reset(tc->ruckig_planner);
            tc->ruckig_planned = 0;
        } else if (!tc->ruckig_planned) {
            need_replan = 1;
        } else {
            // Check key parameters (position control mode)
            int param_changed = (fabs(tc->ruckig_last_maxaccel - maxaccel) > PARAM_EPSILON ||
                                fabs(tc->ruckig_last_maxjerk - maxjerk) > PARAM_EPSILON ||
                                fabs(tc->ruckig_last_target_vel - effective_max_vel) > PARAM_EPSILON ||
                                fabs(tc->ruckig_last_final_vel - effective_target_vel) > PARAM_EPSILON ||
                                fabs(tc->ruckig_last_target_pos - target_pos) > PARAM_EPSILON);

            if (param_changed) {
                need_replan = 1;
            }
        }

        // Replan if needed
        if (need_replan) {
            double replan_pos = current_pos;
            double replan_vel = tc->currentvel;
            double replan_acc = tc->currentacc;

            int plan_result = ruckig_plan_position(tc->ruckig_planner,
                                          replan_pos,            // current position
                                          replan_vel,            // current velocity
                                          replan_acc,            // current acceleration
                                          target_pos,            // target position
                                          effective_target_vel,  // target velocity (finalvel)
                                          0.0,                   // target acceleration (usually 0)
                                          0.0,                   // min velocity (unidirectional)
                                          effective_max_vel,     // max velocity
                                          maxaccel,              // max acceleration
                                          maxjerk);              // max jerk

            /* After the feed override was raised the final velocity can be
             * more than this segment has room to speed up to, and Ruckig
             * finds no trajectory. Rather than going on at the old speed
             * to the end of the segment, speed up to what there is room for
             * and leave the rest to the next segment. */
            if (plan_result != 0 && effective_target_vel > replan_vel
                    && scurveSpeedChangeDist(replan_vel, effective_target_vel, maxaccel, maxjerk) > 0.9 * dx) {
                double lo = replan_vel, hi = effective_target_vel;
                int i;
                for (i = 0; i < 30; i++) {
                    double mid = 0.5 * (lo + hi);
                    if (scurveSpeedChangeDist(replan_vel, mid, maxaccel, maxjerk) <= 0.9 * dx) {
                        lo = mid;
                    } else {
                        hi = mid;
                    }
                }
                plan_result = ruckig_plan_position(tc->ruckig_planner,
                                          replan_pos, replan_vel, replan_acc,
                                          target_pos, lo, 0.0, 0.0,
                                          effective_max_vel, maxaccel, maxjerk);
            }

            if (plan_result != 0) {
                if (tc->ruckig_planned) {
                    // Keep using previous trajectory
                    if (!tc->ruckig_fail_logged_pos_replan) {
                        tc->ruckig_fail_logged_pos_replan = 1;
                        rtapi_print_msg(RTAPI_MSG_INFO, "tpCalculateSCurveAccel: ruckig_plan_position failed with result %d (segment %d, reported once)\n", plan_result, tc->id);
                    }
                } else {
                    // First planning attempt failed, fall back to trapezoidal.
                    // Guarded so a segment Ruckig can never solve logs ONCE, not
                    // every servo cycle (the retry loop re-enters here each cycle
                    // until ruckig_planned flips). The flag is cleared by tcInit
                    // on every new segment, so each distinct failure still logs.
                    if (!tc->ruckig_fail_logged_pos_first) {
                        tc->ruckig_fail_logged_pos_first = 1;
                        rtapi_print_msg(RTAPI_MSG_ERR,
                            "Ruckig planning failed (first attempt), Back to tp 0 (segment %d, reported once)\n"
                            "  plan_result: %d\n"
                            "  feed_override: %.6f \n"
                            "  max_vel: %.6f\n"
                            "  cpos: %.6f, tpos: %.6f, dx: %.6f\n"
                            "  cvel: %.6f, tvel: %.6f\n"
                            "  cacc: %.6f\n"
                            "  maxa: %.6f, maxj: %.6f\n",
                            tc->id,
                            plan_result,
                            emcmotStatus->net_feed_scale,
                            effective_max_vel,
                            replan_pos, target_pos, dx,
                            replan_vel, effective_target_vel,
                            replan_acc,
                            maxaccel, maxjerk);
                    }
                    return TP_SCURVE_ACCEL_ERROR;
                }
            } else {
                // Planning succeeded
                rtapi_print_msg(RTAPI_MSG_DBG, "tpCalculateSCurveAccel: ruckig_plan_position succeeded\n");
                tc->ruckig_planned = 1;
                tc->ruckig_trajectory_time = 0.0;
                tc->ruckig_last_maxaccel = maxaccel;
                tc->ruckig_last_maxjerk = maxjerk;
                tc->ruckig_last_target_vel = effective_max_vel;
                tc->ruckig_last_final_vel = effective_target_vel;
                tc->ruckig_last_target_pos = target_pos;
                tc->ruckig_last_use_velocity_control = 0;
                tc->ruckig_last_req_pos = 0.0;
                tc->ruckig_last_feed_override = emcmotStatus->net_feed_scale;
            }
        } else {
            rtapi_print_msg(RTAPI_MSG_DBG, "tpCalculateSCurveAccel: no replan needed, using existing trajectory\n");
        }
    }

    // Get next cycle state from Ruckig planning result
    if (!tc->ruckig_planned) {
        return TP_SCURVE_ACCEL_ERROR;
    }

    double duration = ruckig_get_duration(tc->ruckig_planner);
    double req_v = 0.0, req_a = 0.0, req_j = 0.0;
    double req_pos_value = -1;

    int ruckig_result = ruckig_next_cycle(tc->ruckig_planner,
                                          tc->ruckig_trajectory_time,
                                          tc->cycle_time,
                                          &req_pos_value,
                                          &req_v,
                                          &req_a,
                                          &req_j);

    if (ruckig_result != 0) {
        rtapi_print_msg(RTAPI_MSG_ERR, "tpCalculateSCurveAccel: Ruckig query failed, falling back\n");
        return TP_SCURVE_ACCEL_ERROR;
    }

    // end of the time this cycle queried; Ruckig holds the state at the end
    // of its trajectory past that
    double query_end = tc->ruckig_trajectory_time + tc->cycle_time;

    // Update trajectory time
    tc->ruckig_trajectory_time += tc->cycle_time;

    // Clamp trajectory time to duration to prevent unbounded growth on replan failure
    if (duration > 0.0 && tc->ruckig_trajectory_time > duration) {
        tc->ruckig_trajectory_time = duration;
    }

    // Position coordinate system:
    // - Velocity control mode: ruckig_plan_velocity sets initial position to 0, so Ruckig
    //   returns cumulative displacement from 0. Compute per-cycle delta and add to tc->progress.
    // - Position control mode: ruckig_plan_position uses tc->progress as initial position,
    //   so Ruckig returns position directly in tc->progress coordinates.
    if (use_velocity_control) {
        // Velocity control: compute displacement delta from cumulative Ruckig position
        double ruckig_original_pos = req_pos_value;
        double displacement_delta = req_pos_value - tc->ruckig_last_req_pos;
        // past its end the velocity profile goes on at the speed it reached
        // (zero for a stop, the max velocity after slowing down to it)
        if (duration > 0.0 && query_end > duration) {
            displacement_delta += (query_end - duration) * req_v;
        }
        double disp_sign = (tcGetTarget(tc, TC_DIR_FORWARD) > tcGetTarget(tc, TC_DIR_REVERSE)) ? 1 : -1;
        req_pos_value = tc->progress + disp_sign * displacement_delta;
        tc->ruckig_last_req_pos = ruckig_original_pos;
    } else {
        // Position control: Ruckig position is already in tc->progress coordinates
        tc->ruckig_last_req_pos = 0.0;
    }

    // Output results — trust Ruckig's S-curve planning
    *acc = req_a;
    *vel_desired = req_v;
    *jerk = req_j;
    if (req_pos) {
        *req_pos = req_pos_value;
    }
    *pos_error = dx - (req_pos_value - tc->progress);

    // Determine acceleration vs deceleration phase
    int res = (req_a < 0.0 || (req_a == 0.0 && req_v < tc->currentvel)) ?
              TP_SCURVE_ACCEL_DECEL : TP_SCURVE_ACCEL_ACCEL;

    /* DECEL becomes tc->on_final_decel, which lets a parabolic blend into
     * the next segment start (tcIsBlending). Slowing down for a lower feed
     * override far from the end is not the final deceleration: a blend
     * started there runs the next segment while this one still has its
     * whole length to go, and the path is offset by the next segment. Only
     * within the distance it takes to stop is it the final one. */
    if (res == TP_SCURVE_ACCEL_DECEL
            && dx > 1.2 * stoppingDist(req_v, req_a, maxaccel, maxjerk) + req_v * tc->cycle_time) {
        res = TP_SCURVE_ACCEL_ACCEL;
    }

    return res;
}

void tpToggleDIOs(TC_STRUCT * const tc) {

    int i=0;
    if (tc->syncdio.anychanged != 0) { // we have DIO's to turn on or off
        for (i=0; i < emcmotConfig->numDIO; i++) {
            if (!(tc->syncdio.dio_mask & (1 << i))) continue;
            if (tc->syncdio.dios[i] > 0) _DioWrite(i, 1); // turn DIO[i] on
            if (tc->syncdio.dios[i] < 0) _DioWrite(i, 0); // turn DIO[i] off
        }
        for (i=0; i < emcmotConfig->numAIO; i++) {
            if (!(tc->syncdio.aio_mask & (1 << i))) continue;
            _AioWrite(i, tc->syncdio.aios[i]); // set AIO[i]
        }
        tc->syncdio.anychanged = 0; //we have turned them all on/off, nothing else to do for this TC the next time
    }
}


/**
 * Handle special cases for rigid tapping.
 * This function deals with updating the goal position and spindle position
 * during a rigid tap cycle. In particular, the target and spindle goal need to
 * be carefully handled since we're reversing direction.
 */
STATIC void tpUpdateRigidTapState(TP_STRUCT const * const tp,
        TC_STRUCT * const tc) {

    static double old_spindlepos;
    double new_spindlepos = emcmotStatus->spindle_status[tp->spindle.spindle_num].spindleRevs;
    if (emcmotStatus->spindle_status[tp->spindle.spindle_num].direction < 0)
    	new_spindlepos = -new_spindlepos;

    switch (tc->coords.rigidtap.state) {
        case RIGIDTAP_START:
            old_spindlepos = new_spindlepos;
            tc->coords.rigidtap.state = TAPPING;
            /* Fallthrough */
        case TAPPING:
            tc_debug_print("TAPPING\n");
            if (tc->progress >= tc->coords.rigidtap.reversal_target) {
                // command reversal
            	emcmotStatus->spindle_status[tp->spindle.spindle_num].speed *= -1.0 * tc->coords.rigidtap.reversal_scale;
                tc->coords.rigidtap.state = REVERSING;
            }
            break;
        case REVERSING:
            tc_debug_print("REVERSING\n");
            if (new_spindlepos < old_spindlepos) {
                PmCartesian start, end;
                PmCartLine *aux = &tc->coords.rigidtap.aux_xyz;
                // we've stopped, so set a new target at the original position
                tc->coords.rigidtap.spindlerevs_at_reversal = new_spindlepos + tp->spindle.offset;

                pmCartLinePoint(&tc->coords.rigidtap.xyz, tc->progress, &start);
                end = tc->coords.rigidtap.xyz.start;
                pmCartLineInit(aux, &start, &end);
                rtapi_print_msg(RTAPI_MSG_DBG, "old target = %f", tc->target);
                tc->coords.rigidtap.reversal_target = aux->tmag;
                tc->target = aux->tmag + 10. * tc->uu_per_rev;
                tc->progress = 0.0;
                rtapi_print_msg(RTAPI_MSG_DBG, "new target = %f", tc->target);

                tc->coords.rigidtap.state = RETRACTION;
            }
            old_spindlepos = new_spindlepos;
            tc_debug_print("Spindlepos = %f\n", new_spindlepos);
            break;
        case RETRACTION:
            tc_debug_print("RETRACTION\n");
            if (tc->progress >= tc->coords.rigidtap.reversal_target) {
            	emcmotStatus->spindle_status[tp->spindle.spindle_num].speed *= -1 / tc->coords.rigidtap.reversal_scale;
                tc->coords.rigidtap.state = FINAL_REVERSAL;
            }
            break;
        case FINAL_REVERSAL:
            tc_debug_print("FINAL_REVERSAL\n");
            if (new_spindlepos > old_spindlepos) {
                PmCartesian start, end;
                PmCartLine *aux = &tc->coords.rigidtap.aux_xyz;
                pmCartLinePoint(aux, tc->progress, &start);
                end = tc->coords.rigidtap.xyz.start;
                pmCartLineInit(aux, &start, &end);
                tc->target = aux->tmag;
                tc->progress = 0.0;
                //No longer need spindle sync at this point
                tc->synchronized = 0;
                tc->target_vel = tc->maxvel;

                tc->coords.rigidtap.state = FINAL_PLACEMENT;
            }
            old_spindlepos = new_spindlepos;
            break;
        case FINAL_PLACEMENT:
            tc_debug_print("FINAL_PLACEMENT\n");
            // this is a regular move now, it'll stop at target above.
            break;
    }
}


/**
 * Update emcMotStatus with information about trajectory motion.
 * Based on the specified trajectory segment tc, read its progress and status
 * flags. Then, update the emcmotStatus structure with this information.
 */
STATIC int tpUpdateMovementStatus(TP_STRUCT * const tp, TC_STRUCT const * const tc ) {


    if (!tp) {
        return TP_ERR_FAIL;
    }

    if (!tc) {
        // Assume that we have no active segment, so we should clear out the status fields
        emcmotStatus->distance_to_go = 0;
        emcmotStatus->enables_queued = emcmotStatus->enables_new;
        emcmotStatus->requested_vel = 0;
        emcmotStatus->current_vel = 0;
        emcmotStatus->spindleSync = 0;

        // Clear S-curve motion state
        emcmotStatus->current_acc = 0;
        emcmotStatus->current_jerk = 0;
        emcmotStatus->current_dir.x = 0;
        emcmotStatus->current_dir.y = 0;
        emcmotStatus->current_dir.z = 0;

        emcPoseZero(&emcmotStatus->dtg);

        tp->motionType = 0;
        tp->activeDepth = 0;
        return TP_ERR_STOPPED;
    }

    EmcPose tc_pos;
    tcGetEndpoint(tc, &tc_pos);

    tc_debug_print("tc id = %u canon_type = %u motion_type = %u\n",
            tc->id, tc->canon_motion_type, tc->motion_type);
    tp->motionType = tc->canon_motion_type;
    tp->activeDepth = tc->active_depth;
    emcmotStatus->distance_to_go = tc->target - tc->progress;
    emcmotStatus->enables_queued = tc->enables;
    // report our line number to the guis
    tp->execId = tc->id;
    emcmotStatus->requested_vel = tc->reqvel;
    emcmotStatus->current_vel = tc->currentvel;
    if (tc->motion_type == TC_LINEAR && tc->warp_stretch > 0.0) {
        // along the line, not along its stretched progress
        emcmotStatus->distance_to_go = (1.0 - tcLineFraction(tc, tc->progress)) * tc->target / tc->warp_stretch;
        emcmotStatus->current_vel *= tcLineRate(tc, tc->progress) / tc->warp_stretch;
    }

    // Output accurate S-curve motion state (for accurate jerk calculation)
    emcmotStatus->current_acc = tc->currentacc;
    emcmotStatus->current_jerk = tc->currentjerk;

    // Get current motion direction unit vector (precise tangent at current progress)
    PmCartesian dir;
    if (tcGetCurrentTangentUnitVector(tc, &dir) == 0) {
        emcmotStatus->current_dir = dir;
    } else {
        // If direction unavailable, use zero vector
        emcmotStatus->current_dir.x = 0;
        emcmotStatus->current_dir.y = 0;
        emcmotStatus->current_dir.z = 0;
    }

    emcPoseSub(&tc_pos, &tp->currentPos, &emcmotStatus->dtg);
    return TP_ERR_OK;
}


/**
 * Do a parabolic blend by updating the nexttc.
 * Perform the actual blending process by updating the target velocity for the
 * next segment, then running a cycle update.
 */
STATIC void tpUpdateBlend(TP_STRUCT * const tp, TC_STRUCT * const tc,
        TC_STRUCT * const nexttc) {

    if (!nexttc) {
        return;
    }
    double save_vel = nexttc->target_vel;
    bool is_abort = false;

    if (tpGetFeedScale(tp, nexttc) > TP_VEL_EPSILON) {
        double dv = tc->vel_at_blend_start - tc->currentvel;
        double vel_start = fmax(tc->vel_at_blend_start, TP_VEL_EPSILON);
        // Clip the ratio at 1 and 0
        double blend_progress = fmax(fmin(dv / vel_start, 1.0), 0.0);
        double blend_scale = tc->vel_at_blend_start / tc->blend_vel;
        nexttc->target_vel = blend_progress * nexttc->blend_vel * blend_scale;
        // Mark the segment as blending so we handle the new target velocity properly
        nexttc->is_blending = true;
        // Don't copy cycle_time - if tc has a partial split time, nexttc gets acc spikes
        // nexttc->cycle_time = tc->cycle_time;
    } else {
        // Drive the target velocity to zero since we're stopping
        nexttc->target_vel = 0.0;
        save_vel = 0.0;
        is_abort = true;
    }

    int mode = 0;
    if(is_abort) mode = 0;
    else mode = 1;
    
    // Secondary segment of an active parabolic blend: it overlaps the primary
    // this cycle, so the 1/2 accel split applies.
    tpUpdateCycle(tp, nexttc, NULL, &mode, 1);
    //Restore the original target velocity
    nexttc->target_vel = save_vel;
}


/**
 * Cleanup if tc is not valid (empty queue).
 * If the program ends, or we hit QUEUE STARVATION, do a soft reset on the trajectory planner.
 * TODO merge with tpClear?
 */
STATIC void tpHandleEmptyQueue(TP_STRUCT * const tp)
{

    tpReleaseQueuedPlanners(tp);
    tcqInit(&tp->queue);
    tpForgetJoints(tp);
    tp->goalPos = tp->currentPos;
    tp->done = 1;
    tp->depth = tp->activeDepth = 0;
    tp->aborting = 0;
    tp->execId = 0;
    tp->motionType = 0;

    tpUpdateMovementStatus(tp, NULL);

    tpResume(tp);
}

/** Wrapper function to unlock rotary axes */
STATIC void tpSetRotaryUnlock(int axis, int unlock) {
    _SetRotaryUnlock(axis, unlock);
}

/** Wrapper function to check rotary axis lock */
STATIC int tpGetRotaryIsUnlocked(int axis) {
    return _GetRotaryIsUnlocked(axis);
}


/**
 * Cleanup after a trajectory segment is complete.
 * If the current move is complete and we're not waiting on the spindle for
 * const this move, then pop if off the queue and perform cleanup operations.
 * Finally, get the next move in the queue.
 */
STATIC int tpCompleteSegment(TP_STRUCT * const tp,
        TC_STRUCT * const tc) {

    if (tp->spindle.waiting_for_atspeed == tc->id) {
        return TP_ERR_FAIL;
    }

    // if we're synced, and this move is ending, save the
    // spindle position so the next synced move can be in
    // the right place.
    if(tc->synchronized != TC_SYNC_NONE) {
        tp->spindle.offset += tc->target / tc->uu_per_rev;
    } else {
        tp->spindle.offset = 0.0;
    }

    if(tc->indexer_jnum != -1) {
        // this was an indexing move, so before we remove it we must
        // relock the joint for the locking indexer axis
        tpSetRotaryUnlock(tc->indexer_jnum, 0);
        // if it is now locked, fall through and remove the finished move.
        // otherwise, just come back later and check again
        if(tpGetRotaryIsUnlocked(tc->indexer_jnum))
            return TP_ERR_FAIL;
    }

    // a joint interpolated segment leaves its end joints behind for the
    // servo thread: it asks after the segment is gone, and would otherwise
    // invert the end position with the previous cycle's joints as seed
    if (tc->motion_type == TC_JOINT) {
        int i;
        for (i = 0; i < EMCMOT_MAX_JOINTS; i++) { tp->joint_end[i] = tc->coords.joint.end[i]; }
        tp->joint_end_valid = 1;
        if (tp->joint_segments_queued > 0) { tp->joint_segments_queued--; }
    }

    //Clear status flags associated since segment is done
    //TODO stuff into helper function?
    tc->active = 0;
    tc->remove = 0;
    tc->is_blending = 0;
    tc->splitting = 0;
    tc->cycle_time = tp->cycleTime;
    //Velocities are by definition zero for a non-active segment
    tc->currentvel = 0.0;
    tc->term_vel = 0.0;

    // Clean up Ruckig planner resources
    tcCleanupRuckig(tc);

    //TODO make progress to match target?
    // done with this move
    if (tp->reverse_run) {
        tcqBackStep(&tp->queue);
        tp_debug_print("Finished reverse run of tc id %d\n", tc->id);
    } else {
        int res_pop = tcqPop(&tp->queue);
        if (res_pop) rtapi_print_msg(RTAPI_MSG_ERR,"Got error %d from tcqPop!\n", res_pop);
        tp_debug_print("Finished tc id %d\n", tc->id);
    }

    return TP_ERR_OK;
}


/**
 * Handle an abort command.
 * Based on the current motion state, handle the consequences of an abort command.
 */
STATIC tp_err_t tpHandleAbort(TP_STRUCT * const tp, TC_STRUCT * const tc,
        TC_STRUCT * const nexttc) {

    if(!tp->aborting) {
        //Don't need to do anything if not aborting
        return TP_ERR_NO_ACTION;
    }
    //If the motion has stopped, then it's safe to reset the TP struct.
    if( MOTION_ID_VALID(tp->spindle.waiting_for_index) ||
            MOTION_ID_VALID(tp->spindle.waiting_for_atspeed) ||
            (tc->currentvel == 0.0 && (!nexttc || nexttc->currentvel == 0.0))) {
        /* stopped inside a joint interpolated segment: the machine is
           where the joints put it, which the servo thread found from them
           last cycle, not on the chord this planner reports; the joints
           are handed out as an end so that they stay where they are */
        double stop_joints[EMCMOT_MAX_JOINTS] = {0};
        int joint_stop = tc->active && tcGetJointPos(tc, stop_joints) > 0;
        /* stopped inside a line steered through a pole: the tool points
           where the steered joints put it, off the line's own pose, and
           the planner stays there, so that the servo thread's inverse,
           seeded from those joints, keeps them */
        if (tc->active && tc->motion_type == TC_LINEAR && tc->steer_n) {
            tp->currentPos = emcmotStatus->carte_pos_cmd;
        }
        tpReleaseQueuedPlanners(tp);
        tcqInit(&tp->queue);
        tpForgetJoints(tp);
        if (joint_stop) {
            int i;
            for (i = 0; i < EMCMOT_MAX_JOINTS; i++) { tp->joint_end[i] = stop_joints[i]; }
            tp->joint_end_valid = 1;
            tp->currentPos = emcmotStatus->carte_pos_cmd;
        }
        tp->goalPos = tp->currentPos;
        tp->done = 1;
        tp->depth = tp->activeDepth = 0;
        tp->aborting = 0;
        tp->execId = 0;
        tp->motionType = 0;
        tp->synchronized = 0;
        tp->reverse_run = 0;
        tp->spindle.waiting_for_index = MOTION_INVALID_ID;
        tp->spindle.waiting_for_atspeed = MOTION_INVALID_ID;
        tpResume(tp);
        return TP_ERR_STOPPED;
    }  //FIXME consistent error codes
    return TP_ERR_SLOWING;
}


/**
 * Check if the spindle has reached the required speed for a move.
 * Returns a "wait" code if the spindle needs to spin up before a move and it
 * has not reached the requested speed, or the spindle index has not been
 * detected.
 */
STATIC tp_err_t tpCheckAtSpeed(TP_STRUCT * const tp, TC_STRUCT * const tc)
{
	int s;
    // this is no longer the segment we were waiting_for_index for
    if (MOTION_ID_VALID(tp->spindle.waiting_for_index) && tp->spindle.waiting_for_index != tc->id)
    {
        rtapi_print_msg(RTAPI_MSG_ERR,
                "Was waiting for index on motion id %d, but reached id %d\n",
                tp->spindle.waiting_for_index, tc->id);
        tp->spindle.waiting_for_index = MOTION_INVALID_ID;
    }

    if (MOTION_ID_VALID(tp->spindle.waiting_for_atspeed) && tp->spindle.waiting_for_atspeed != tc->id)
    {

        rtapi_print_msg(RTAPI_MSG_ERR,
                "Was waiting for atspeed on motion id %d, but reached id %d\n",
                tp->spindle.waiting_for_atspeed, tc->id);
        tp->spindle.waiting_for_atspeed = MOTION_INVALID_ID;
    }

    if (MOTION_ID_VALID(tp->spindle.waiting_for_atspeed)) {
        for (s = 0; s < emcmotConfig->numSpindles; s++){
            if(!emcmotStatus->spindle_status[s].at_speed) {
                // spindle is still not at the right speed, so wait another cycle
                return TP_ERR_WAITING;
            }
        }
        // not waiting any more
        tp->spindle.waiting_for_atspeed = MOTION_INVALID_ID;
    }

    if (MOTION_ID_VALID(tp->spindle.waiting_for_index)) {
        if (emcmotStatus->spindle_status[tp->spindle.spindle_num].spindle_index_enable) {
            /* haven't passed index yet */
            return TP_ERR_WAITING;
        } else {
            rtapi_print_msg(RTAPI_MSG_DBG, "Index seen on spindle %d\n", tp->spindle.spindle_num);
            /* passed index, start the move */
            emcmotStatus->spindleSync = 1;
            tp->spindle.waiting_for_index = MOTION_INVALID_ID;
            tp->spindle.revs = 0;
            tp->spindle.offset = 0.0;
            /* gate on > 0.0, matching tpSyncPositionMode(): a value that does
             * not request a hold there must not suppress the ramp here, or the
             * move would start with neither */
            if (!(tc->angle_offset > 0.0)) {
                /* no angle offset: use sync_accel to ramp up to spindle speed */
                tc->sync_accel = 1;
            }
            /* if angle_offset > 0: tpSyncPositionMode() will hold Z at rest
             * until the spindle reaches angle_offset revolutions past the
             * index pulse, then release to tracking mode */
        }
    }
    return TP_ERR_OK;
}

/**
 * "Activate" a segment being read for the first time.
 * This function handles initial setup of a new segment read off of the queue
 * for the first time.
 */
STATIC tp_err_t tpActivateSegment(TP_STRUCT * const tp, TC_STRUCT * const tc) {

    //Check if already active
    if (!tc || tc->active) {
        return TP_ERR_OK;
    }

    if (!tp) {
        return TP_ERR_MISSING_INPUT;
    }

    if (tp->reverse_run && (tc->motion_type == TC_RIGIDTAP || tc->motion_type == TC_JOINT
                            || tc->synchronized != TC_SYNC_NONE)) {
        //Can't activate a segment with synced motion in reverse
        return TP_ERR_REVERSE_EMPTY;
    }

    /* Based on the INI setting for "cutoff frequency", this calculation finds
     * short segments that can have their acceleration be simple ramps, instead
     * of a trapezoidal motion. This leads to fewer jerk spikes, at a slight
     * performance cost.
     * */
    double cutoff_time = 1.0 / (fmax(emcmotConfig->arcBlendRampFreq, TP_TIME_EPSILON));

    double length = tcGetDistanceToGo(tc, tp->reverse_run);
    // Given what velocities we can actually reach, estimate the total time for the segment under ramp conditions
    double segment_time = 2.0 * length / (tc->currentvel + fmin(tc->finalvel,tpGetRealTargetVel(tp,tc)));


    if (segment_time < cutoff_time &&
            tc->canon_motion_type != EMC_MOTION_TYPE_TRAVERSE &&
            tc->term_cond == TC_TERM_COND_TANGENT &&
            tc->motion_type != TC_RIGIDTAP &&
            length != 0)
    {
        tp_debug_print("segment_time = %f, cutoff_time = %f, ramping\n",
                segment_time, cutoff_time);
        tc->accel_mode = TC_ACCEL_RAMP;
    }

    // Do at speed checks that only happen once
    int needs_atspeed = tc->atspeed ||
        (tc->synchronized == TC_SYNC_POSITION && !(emcmotStatus->spindleSync));

    if (needs_atspeed){
        int s;
        for (s = 0; s < emcmotConfig->numSpindles; s++){
            if (!emcmotStatus->spindle_status[s].at_speed) {
                tp->spindle.waiting_for_atspeed = tc->id;
                return TP_ERR_WAITING;
            }
        }
    }

    if (tc->indexer_jnum != -1) {
        // request that the joint for the locking indexer axis unlock
        tpSetRotaryUnlock(tc->indexer_jnum, 1);
        // if it is unlocked, fall through and start the move.
        // otherwise, just come back later and check again
        if (!tpGetRotaryIsUnlocked(tc->indexer_jnum)) {
            return TP_ERR_WAITING;
        }
    }

    // Temporary debug message
    tp_debug_print("Activate tc id = %d target_vel = %f req_vel = %f final_vel = %f length = %f\n",
            tc->id,
            tc->target_vel,
            tc->reqvel,
            tc->finalvel,
            tc->target);

    tc->active = 1;
    //Do not change initial velocity here, since tangent blending already sets this up
    tp->motionType = tc->canon_motion_type;
    tc->blending_next = 0;
    tc->on_final_decel = 0;

    if (TC_SYNC_POSITION == tc->synchronized && !(emcmotStatus->spindleSync)) {
        tp_debug_print("Setting up position sync\n");
        // if we aren't already synced, wait
        tp->spindle.waiting_for_index = tc->id;
        // ask for an index reset
        emcmotStatus->spindle_status[tp->spindle.spindle_num].spindle_index_enable = 1;
        tp->spindle.offset = 0.0;
        // a fresh index sync: any angle offset on the segment that follows it
        // has yet to be waited out
        tp->spindle.angle_hold_pending = 1;
        rtapi_print_msg(RTAPI_MSG_DBG, "Waiting on sync. spindle_num %d..\n", tp->spindle.spindle_num);
        return TP_ERR_WAITING;
    }

    // Update the modal state displayed by the TP
    tp->execTag = tc->tag;

    return TP_ERR_OK;
}


/**
 * Run velocity mode synchronization.
 * Update requested velocity to follow the spindle's velocity (scaled by feed rate).
 */
STATIC void tpSyncVelocityMode(TP_STRUCT * const tp, TC_STRUCT * const tc, TC_STRUCT * const nexttc) {
    double speed = emcmotStatus->spindle_status[tp->spindle.spindle_num].spindleSpeedIn;
    double pos_error = fabs(speed) * tc->uu_per_rev;
    // Account for movement due to parabolic blending with next segment
    if(nexttc) {
        pos_error -= nexttc->progress;
    }
    tc->target_vel = pos_error;

    if (nexttc && nexttc->synchronized) {
        //If the next move is synchronized too, then match it's
        //requested velocity to the current move
        nexttc->target_vel = tc->target_vel;
    }
}


/**
 * Record a spindle-synchronized overrun for the motion controller to raise.
 * The planner is a separate module and can neither report to the operator nor
 * abort re-entrantly from inside its own cycle.
 */
STATIC void tpSyncOverrun(TP_STRUCT * const tp, double amount)
{
    if (tp->spindle.overrun_reported) {
        return;         /* one per move; it keeps slipping while it stops */
    }
    emcmotStatus->syncOverrunSpindle = tp->spindle.spindle_num + 1;
    emcmotStatus->syncOverrunError = amount;
    tp->spindle.overrun_reported = 1;
    tp->spindle.overrun_cycles = 0;
}


/**
 * Warn when the segment is too short to absorb the lead-in lag.
 * The tracking loop below closes an error e with v = v_spindle + sqrt(e * a),
 * which takes 2 * sqrt(e / a) seconds.
 */
STATIC void tpCheckSyncLeadIn(TC_STRUCT const * const tc, double pos_error)
{
    double accel = tcGetTangentialMaxAccel(tc);
    if (accel <= 0.0) {
        return;
    }
    double err = fabs(pos_error);
    double catchup = tc->currentvel * 2.0 * pmSqrt(err / accel) + err;
    double remaining = tc->target - tc->progress;
    if (catchup > remaining) {
        rtapi_print_msg(RTAPI_MSG_ERR,
                "spindle-synchronized move %d: lead-in too short to reach sync, "
                "need %f more travel\n",
                tc->id, catchup - remaining);
    }
}


/**
 * Run position mode synchronization.
 * Updates requested velocity for a trajectory segment to track the spindle's position.
 */
STATIC void tpSyncPositionMode(TP_STRUCT * const tp, TC_STRUCT * const tc,
        TC_STRUCT * const nexttc ) {

    double spindle_pos = tpGetSignedSpindlePosition(&emcmotStatus->spindle_status[tp->spindle.spindle_num]);
    tp_debug_print("Spindle at %f\n",spindle_pos);
    double spindle_vel, target_vel;
    double oldrevs = tp->spindle.revs;

    if ((tc->motion_type == TC_RIGIDTAP) && (tc->coords.rigidtap.state == RETRACTION ||
                tc->coords.rigidtap.state == FINAL_REVERSAL)) {
            tp->spindle.revs = tc->coords.rigidtap.spindlerevs_at_reversal -
                spindle_pos;
    } else {
        tp->spindle.revs = spindle_pos;
    }

    /* Angle-offset hold: after index, keep the axis at rest until the spindle
     * has advanced angle_offset revolutions (spindle.revs resets to 0 at the
     * index pulse).  angle_hold_pending scopes this to the first segment after
     * the index -- the later segments of a threading pass carry the same
     * angle_offset, and must keep tracking against the offset accumulated by
     * tpCompleteSegment() rather than re-zeroing it here. */
    if (tp->spindle.angle_hold_pending && tc->angle_offset > 0.0) {
        if (tp->spindle.revs < tc->angle_offset) {
            tc->target_vel = 0.0;
            return;
        }
        /* Spindle reached target angle: set offset so pos_desired = 0 now,
         * then fall through to normal tracking (sync_accel stays 0).  The TC's
         * angle_offset is left intact so the segment still describes what was
         * programmed, which a reverse run over it depends on. */
        tp->spindle.offset = tp->spindle.revs;
        tp->spindle.angle_hold_pending = 0;
    }

    double pos_desired = (tp->spindle.revs - tp->spindle.offset) * tc->uu_per_rev;
    double pos_error = pos_desired - tc->progress;

    if(nexttc) {
        pos_error -= nexttc->progress;
    }

    if(tc->sync_accel) {
        // detect when velocities match, and move the target accordingly.
        // acceleration will abruptly stop and we will be on our new target.
        // FIX: this is driven by TP cycle time, not the segment cycle time
        double dt = fmax(tp->cycleTime, TP_TIME_EPSILON);
        spindle_vel = tp->spindle.revs / ( dt * tc->sync_accel++);
        target_vel = spindle_vel * tc->uu_per_rev;
        if(tc->currentvel >= target_vel) {
            tc_debug_print("Hit accel target in pos sync\n");
            // Leave the sync origin on the spindle index. The lag built up
            // while ramping to sync speed is a real position error, so hand it
            // to the tracking loop below; folding it into the origin instead
            // shifts the thread by an amount that grows with spindle speed.
            tc->sync_accel = 0;
            tc->target_vel = target_vel;
            tpCheckSyncLeadIn(tc, pos_error);
        } else {
            tc_debug_print("accelerating in pos_sync\n");
            // beginning of move and we are behind: accel as fast as we can
            tc->target_vel = tc->maxvel;

            /* If the pitch at this speed needs more than the segment can
             * deliver, the handoff above never happens and the whole move runs
             * here clamped.  spindle_vel is revs averaged over the move, so it
             * is smooth enough to compare once settled. */
            if (tc->sync_accel * dt > TP_SYNC_OVERRUN_WINDOW &&
                    target_vel > tc->maxvel * TP_SYNC_OVERRUN_MARGIN) {
                tpSyncOverrun(tp, target_vel - tc->maxvel);
            }
        }
    } else {
        // we have synced the beginning of the move as best we can -
        // track position (minimize pos_error).
        tc_debug_print("tracking in pos_sync\n");
        spindle_vel = (tp->spindle.revs - oldrevs) / tp->cycleTime;
        target_vel = spindle_vel * tc->uu_per_rev;
        /* Correct the position error without losing the spindle: rise above
         * the tracking velocity v_0 and come back to it, so the area of the
         * blip is the error.
         *
         * velocity
         * |          v_p
         * |         /\
         * |        /..\         v_0
         * |--------....-----------
         * |        ....
         * |        ....
         * |_________________________
         *         |----| t      time
         *
         * That gives v_p = sqrt(v_0^2 + x_err*a_max).  The
         * old form added sqrt(x_err*a_max) to v_0, which is the same with v_0
         * taken as zero, so it over-corrected and its gain diverged as the
         * error went to zero, limit-cycling at the servo rate.
         * From robEllenberg, PR #581. */
        double dt = fmax(tp->cycleTime, TP_TIME_EPSILON);
        double a_max = tcGetTangentialMaxAccel(tc);
        double v_sq = pmSq(target_vel) + pos_error * a_max;
        tc->target_vel = pmSqrt(fmax(v_sq, 0.0));

        /* Rigid tap reversals move the target by design, so watch only the
         * tapping pass. */
        bool tap_reversing = (tc->motion_type == TC_RIGIDTAP) &&
            (tc->coords.rigidtap.state != TAPPING);

        /* Only an axis pinned at its ceiling can be outrun.  Below it the
         * error grows for reasons a correct G33 has anyway: the spindle turns
         * while the axis ramps up, and again while it stops on the endpoint. */
        bool saturated = tc->currentvel >= tc->maxvel * TP_SYNC_OVERRUN_CEILING;
        int window_cycles = (int)(TP_SYNC_OVERRUN_WINDOW / dt);
        if (window_cycles < 1) {
            window_cycles = 1;
        }

        if (!tap_reversing && saturated) {
            if (tp->spindle.overrun_cycles == 0) {
                tp->spindle.overrun_revs = tp->spindle.revs;
            }
            if (++tp->spindle.overrun_cycles >= window_cycles) {
                double window = window_cycles * dt;
                double demand = fabs(tp->spindle.revs - tp->spindle.overrun_revs)
                                * fabs(tc->uu_per_rev) / window;
                if (demand > tc->maxvel * TP_SYNC_OVERRUN_MARGIN) {
                    tpSyncOverrun(tp, demand - tc->maxvel);
                }
                tp->spindle.overrun_cycles = 0;
            }
        } else {
            tp->spindle.overrun_cycles = 0;
        }
    }

    //Finally, clip requested velocity at zero
    if (tc->target_vel < 0.0) {
        tc->target_vel = 0.0;
    }

    if (nexttc && nexttc->synchronized) {
        //If the next move is synchronized too, then match it's
        //requested velocity to the current move
        nexttc->target_vel = tc->target_vel;
    }
}


/**
 * Perform parabolic blending if needed between segments and handle status updates.
 * This isolates most of the parabolic blend stuff to make the code path
 * between tangent and parabolic blends easier to follow.
 */
STATIC int tpDoParabolicBlending(TP_STRUCT * const tp, TC_STRUCT * const tc,
        TC_STRUCT * const nexttc) {

    tc_debug_print("in DoParabolicBlend\n");
    tpUpdateBlend(tp,tc,nexttc);

    /* Status updates */
    //Decide which segment we're in depending on which is moving faster
    if(tc->currentvel > nexttc->currentvel) {
        tpUpdateMovementStatus(tp, tc);
    } else {
        tpToggleDIOs(nexttc);
        tpUpdateMovementStatus(tp, nexttc);
    }
#ifdef TP_SHOW_BLENDS
    // hack to show blends in axis
    tp->motionType = 0;
#endif

    //Update velocity status based on both tc and nexttc
    emcmotStatus->current_vel = tc->currentvel + nexttc->currentvel;

    return TP_ERR_OK;
}


/**
 * Do a complete update on one segment.
 * Handles the majority of updates on a single segment for the current cycle.
 */
STATIC int tpUpdateCycle(TP_STRUCT * const tp,
        TC_STRUCT * const tc, TC_STRUCT const * const nexttc, int* mode, int in_overlap) {

    //placeholders for position for this update
    EmcPose before;

    //Store the current position due to this TC
    tcGetPos(tc, &before);

    // Update the start velocity if we're not blending yet
    if (!tc->blending_next) {
        tc->vel_at_blend_start = tc->currentvel;
    }

    // Run cycle update with stored cycle time
    int res_accel = 1;
    double acc=0, vel_desired=0;
    int planner_type = GET_TRAJ_PLANNER_TYPE();

    if(mode == NULL) planner_type = 0;

    /* Position sync tracks the spindle every cycle: tpSyncPositionMode() sizes
     * its correction for an acceleration that changes at once, so the delay of
     * a jerk limit makes the axis oscillate around the spindle.  Run these
     * segments trapezoidal, as the S-curve failure fallback below does. */
    if (mode && tc->synchronized == TC_SYNC_POSITION) {
        planner_type = 0;
        *mode = TP_SCURVE_ACCEL_ERROR;
    }

    if(planner_type != 1){
        // If the slowdown is not too great, use velocity ramping instead of trapezoidal velocity
        // Also, don't ramp up for parabolic blends
        if (tc->accel_mode && tc->term_cond == TC_TERM_COND_TANGENT) {
            if(planner_type == 0)
                res_accel = tpCalculateRampAccel(tp, tc, nexttc, &acc, &vel_desired, in_overlap);
        }

        // Check the return in case the ramp calculation failed, fall back to trapezoidal
        if (res_accel != TP_ERR_OK) {
            if(planner_type == 0)
                tpCalculateTrapezoidalAccel(tp, tc, nexttc, &acc, &vel_desired, in_overlap);
        }

        tcUpdateDistFromAccel(tc, acc, vel_desired, tp->reverse_run);
        tpDebugCycleInfo(tp, tc, nexttc, acc);
    }else{
        if(*mode == 1){
            double jerk;
            double perror;
            double req_pos = -1.0;  // -1.0 means not provided
            tc->cycle_time = tp->cycleTime;

            int is_dec = tpCalculateSCurveAccel(tp, tc, nexttc, &acc, &jerk, &vel_desired, &perror, 1, &req_pos, in_overlap);
            if(is_dec == TP_SCURVE_ACCEL_ERROR){ //If the calculation fails, revert to T-shaped acceleration/deceleration.
                *mode = TP_SCURVE_ACCEL_ERROR;
                res_accel = 1;
                acc=0, vel_desired=0;
                if (tc->accel_mode && tc->term_cond == TC_TERM_COND_TANGENT) {
                    res_accel = tpCalculateRampAccel(tp, tc, nexttc, &acc, &vel_desired, in_overlap);
                }
                // Check the return in case the ramp calculation failed, fall back to trapezoidal
                if (res_accel != TP_ERR_OK) {
                    tpCalculateTrapezoidalAccel(tp, tc, nexttc, &acc, &vel_desired, in_overlap);
                }
                tcUpdateDistFromAccel(tc, acc, vel_desired, tp->reverse_run);
            }else{
                tcUpdateDistFromSCurveAccel(tc, acc, jerk, vel_desired, perror, tp->reverse_run, 0, req_pos);
            }
        }else{
            double jerk;
            double perror;
            double req_pos = -1.0;  // -1.0 means not provided
            int is_dec = tpCalculateSCurveAccel(tp, tc, nexttc, &acc, &jerk, &vel_desired, &perror, 0, &req_pos, in_overlap);
            if(is_dec == TP_SCURVE_ACCEL_ERROR){ //If the calculation fails, revert to T-shaped acceleration/deceleration.
                *mode = TP_SCURVE_ACCEL_ERROR;
                res_accel = 1;
                acc=0, vel_desired=0;
                if (tc->accel_mode && tc->term_cond == TC_TERM_COND_TANGENT) {
                    res_accel = tpCalculateRampAccel(tp, tc, nexttc, &acc, &vel_desired, in_overlap);
                }
                // Check the return in case the ramp calculation failed, fall back to trapezoidal
                if (res_accel != TP_ERR_OK) {
                    tpCalculateTrapezoidalAccel(tp, tc, nexttc, &acc, &vel_desired, in_overlap);
                }
                tcUpdateDistFromAccel(tc, acc, vel_desired, tp->reverse_run);
            }else{
                tcUpdateDistFromSCurveAccel(tc, acc, jerk, vel_desired, perror, tp->reverse_run, is_dec, req_pos);
            }
        }
        tpDebugCycleInfo(tp, tc, nexttc, acc);

    }

    /* A cycle can run trapezoidal under the S-curve planner (Ruckig
     * failed, no jerk limit, position sync): its jerk is the step in
     * acceleration over the cycle time, and over the part cycle after a
     * split that is no motion to extrapolate the end from. */
    int scurve = planner_type == 1 && *mode != TP_SCURVE_ACCEL_ERROR;

    //Check if we're near the end of the cycle and set appropriate changes
    tpCheckEndCondition(tp, tc, nexttc, in_overlap, scurve);

    EmcPose displacement;

    // Calculate displacement
    tcGetPos(tc, &displacement);
    emcPoseSelfSub(&displacement, &before);

    //Store displacement (checking for valid pose)
    int res_set = tpAddCurrentPos(tp, &displacement);

#ifdef TC_DEBUG
    double mag;
    emcPoseMagnitude(&displacement, &mag);
    tc_debug_print("cycle movement = %f\n", mag);
#endif

    return res_set;
}


/**
 * Send default values to status structure.
 */
STATIC int tpUpdateInitialStatus(TP_STRUCT const * const tp) {
    // Update queue length
    emcmotStatus->tcqlen = tcqLen(&tp->queue);
    // Set default value for requested speed
    emcmotStatus->requested_vel = 0.0;
    //FIXME test if we can do this safely
    emcmotStatus->current_vel = 0.0;
    return TP_ERR_OK;
}


/**
 * True when tc will blend parabolically into nexttc. Its final decel is the
 * blend overlap, so the whole approach has to be planned at the half rate.
 */
STATIC inline int tcBlendsIntoNext(TC_STRUCT const * const tc, TC_STRUCT const * const nexttc)
{
    return nexttc != NULL && tc->term_cond == TC_TERM_COND_PARABOLIC;
}

/**
 * A segment running alone plans its stop at the full rate. Once a half-rate
 * stop no longer fits, a late successor can't be blended into it any more:
 * end with an exact stop instead.
 */
STATIC void tpCommitLoneStop(TP_STRUCT const * const tp, TC_STRUCT * const tc)
{
    double a_half = tcGetCycleMaxAccel(tc, 1);
    double dx = tcGetDistanceToGo(tc, tp->reverse_run);
    // one cycle of margin for a successor queued before the next plan
    double dx_stop = pmSq(tc->currentvel) / (2.0 * a_half) + tc->currentvel * tp->cycleTime;

    if (dx < dx_stop) {
        tp_debug_print("segment %d alone past half-rate stop point, exact stop\n", tc->id);
        tcSetTermCond(tc, NULL, TC_TERM_COND_EXACT);
    }
}

/**
 * Flag a segment as needing a split cycle.
 * In addition to flagging a segment as splitting, do any preparations to store
 * data for the next cycle.
 */
STATIC inline int tcSetSplitCycle(TC_STRUCT * const tc, double split_time,
        double v_f)
{
    tp_debug_print("split time for id %d is %.16g\n", tc->id, split_time);
    if (tc->splitting != 0 && split_time > 0.0) {
        rtapi_print_msg(RTAPI_MSG_ERR,"already splitting on id %d with cycle time %.16g, dx = %.16g, split time %.12g\n",
                tc->id,
                tc->cycle_time,
                tc->target-tc->progress,
                split_time);
        return TP_ERR_FAIL;
    }
    tc->splitting = 1;
    tc->cycle_time = split_time;
    tc->term_vel = v_f;
    return 0;
}


/**
 * Check remaining time in a segment and calculate split cycle if necessary.
 * This function estimates how much time we need to complete the next segment.
 * If it's greater than one timestep, then we do nothing and carry on. If not,
 * then we flag the segment as "splitting", so that during the next cycle,
 * it handles the transition to the next segment.
 */
/**
 * Split time for the S-curve planner: when within the next cycle the
 * segment reaches its end, from the motion it is actually making.
 *
 * The estimate below for the trapezoidal planner assumes the speed goes
 * straight to the final velocity. Under the S-curve planner the speed
 * changes over many cycles: after a feed override change the segment can
 * end at a speed well away from the final velocity of the new override,
 * and that estimate puts the end too early or too late in the cycle. The
 * part of the cycle given to the next segment is then too short or too
 * long, and the position steps by the difference, a one cycle dip or
 * bump in the speed that is a jerk far above the limit.
 *
 * The motion keeps its current jerk for the rest of the cycle, which is
 * what the profile does except where it changes phase within the cycle.
 */
STATIC int tpCheckEndConditionSCurve(TP_STRUCT const * const tp, TC_STRUCT * const tc, double dx)
{
    double v = tc->currentvel, a = tc->currentacc, j = tc->currentjerk;
    double T = tp->cycleTime;
#define SC_DIST(t) ((t) * (v + (t) * (a / 2.0 + (t) * j / 6.0)))
#define SC_VEL(t) (v + (t) * (a + (t) * j / 2.0))
    if (SC_DIST(T) < dx) {
        // not reaching the end in the next cycle (or slowing to a stop
        // short of it, which the profile does not do)
        return TP_ERR_NO_ACTION;
    }
    /* first time the distance reaches dx: on [0, T] it rises while the
     * speed is positive, bisection to well below a nanosecond */
    double lo = 0.0, hi = T;
    int i;
    for (i = 0; i < 40; i++) {
        double mid = 0.5 * (lo + hi);
        if (SC_DIST(mid) < dx && SC_VEL(mid) > 0.0) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    double dt = hi;
    double v_f = fmax(SC_VEL(dt), 0.0);
#undef SC_DIST
#undef SC_VEL
    if (dt < TP_TIME_EPSILON) {
        tc->progress = tcGetTarget(tc, tp->reverse_run);
        tcSetSplitCycle(tc, 0.0, v_f);
    } else {
        tcSetSplitCycle(tc, dt, v_f);
    }
    return TP_ERR_OK;
}

STATIC int tpCheckEndCondition(TP_STRUCT const * const tp, TC_STRUCT * const tc, TC_STRUCT const * const nexttc, int in_overlap, int scurve) {

    //Assume no split time unless we find otherwise
    tc->cycle_time = tp->cycleTime;
    tc->split_scurve = scurve;
    //Initial guess at dt for next round
    double dx = tcGetDistanceToGo(tc, tp->reverse_run);
    tc_debug_print("tpCheckEndCondition: dx = %e\n",dx);

    if (dx <= TP_POS_EPSILON) {
        //If the segment is close to the target position, then we assume that it's done.
        tp_debug_print("close to target, dx = %.12f\n",dx);
        //Force progress to land exactly on the target to prevent numerical errors.
        tc->progress = tcGetTarget(tc, tp->reverse_run);

        if (!tp->reverse_run) {
            tcSetSplitCycle(tc, 0.0, tc->currentvel);
        }
        if (tc->term_cond == TC_TERM_COND_STOP || tc->term_cond == TC_TERM_COND_EXACT || tp->reverse_run) {
            tc->remove = 1;
        }
        return TP_ERR_OK;
    } else if (tp->reverse_run) {
        return TP_ERR_NO_ACTION;
    } else if (tc->term_cond == TC_TERM_COND_STOP || tc->term_cond == TC_TERM_COND_EXACT) {
        return TP_ERR_NO_ACTION;
    }


    if (scurve) {
        return tpCheckEndConditionSCurve(tp, tc, dx);
    }

    double v_f = tpGetRealFinalVel(tp, tc, nexttc);
    double v_avg = (tc->currentvel + v_f) / 2.0;

    //Check that we have a non-zero "average" velocity between now and the
    //finish. If not, it means that we have to accelerate from a stop, which
    //will take longer than the minimum 2 timesteps that each segment takes, so
    //we're safely far form the end.

    //Get dt assuming that we can magically reach the final velocity at
    //the end of the move.
    //
    //KLUDGE: start with a value below the cutoff
    double dt = TP_TIME_EPSILON / 2.0;
    if (v_avg > TP_VEL_EPSILON) {
        //Get dt from distance and velocity (avoid div by zero)
        dt = fmax(dt, dx / v_avg);
    } else {
        if ( dx > (v_avg * tp->cycleTime) && dx > TP_POS_EPSILON) {
            tc_debug_print(" below velocity threshold, assuming far from end\n");
            return TP_ERR_NO_ACTION;
        }
    }

    //Calculate the acceleration this would take:

    double dv = v_f - tc->currentvel;
    double a_f = dv / dt;

    //If this is a valid acceleration, then we're done. If not, then we solve
    //for v_f and dt given the max acceleration allowed.
    double a_max = tcGetCycleMaxAccel(tc, in_overlap);

    //If we exceed the maximum acceleration, then the dt estimate is too small.
    double a = a_f;
    int recalc = sat_inplace(&a, a_max);

    //Need to recalculate vf and above
    if (recalc) {
        tc_debug_print(" recalculating with a_f = %f, a = %f\n", a_f, a);
        double disc = pmSq(tc->currentvel / a) + 2.0 / a * dx;
        if (disc < 0) {
            //Should mean that dx is too big, i.e. we're not close enough
            tc_debug_print(" dx = %f, too large, not at end yet\n",dx);
            return TP_ERR_NO_ACTION;
        }

        if (disc < TP_TIME_EPSILON * TP_TIME_EPSILON) {
            tc_debug_print("disc too small, skipping sqrt\n");
            dt =  -tc->currentvel / a;
        } else if (a > 0) {
            tc_debug_print("using positive sqrt\n");
            dt = -tc->currentvel / a + pmSqrt(disc);
        } else {
            tc_debug_print("using negative sqrt\n");
            dt = -tc->currentvel / a - pmSqrt(disc);
        }

        tc_debug_print(" revised dt = %f\n", dt);
        //Update final velocity with actual result
        v_f = tc->currentvel + dt * a;
    }

    if (dt < TP_TIME_EPSILON) {
        //Close enough, call it done
        tc_debug_print("revised dt small, finishing tc\n");
        tc->progress = tcGetTarget(tc, tp->reverse_run);
        tcSetSplitCycle(tc, 0.0, v_f);
    } else if (dt < tp->cycleTime ) {
        tc_debug_print(" corrected v_f = %f, a = %f\n", v_f, a);
        tcSetSplitCycle(tc, dt, v_f);
    } else {
        tc_debug_print(" dt = %f, not at end yet\n",dt);
        return TP_ERR_NO_ACTION;
    }
    return TP_ERR_OK;
}


STATIC int tpHandleSplitCycle(TP_STRUCT * const tp, TC_STRUCT * const tc,
        TC_STRUCT * const nexttc)
{
    if (tc->remove) {
        //Don't need to update since this segment is flagged for removal
        return TP_ERR_NO_ACTION;
    }

    //Pose data to calculate movement due to finishing current TC
    EmcPose before;
    tcGetPos(tc, &before);

    tp_debug_print("tc id %d splitting\n",tc->id);
    //Shortcut tc update by assuming we arrive at end
    tc->progress = tcGetTarget(tc,tp->reverse_run);
    //Get displacement from prev. position
    EmcPose displacement;
    tcGetPos(tc, &displacement);
    emcPoseSelfSub(&displacement, &before);

    // Update tp's position (checking for valid pose)
    tpAddCurrentPos(tp, &displacement);

#ifdef TC_DEBUG
    double mag;
    emcPoseMagnitude(&displacement, &mag);
    tc_debug_print("cycle movement = %f\n",mag);
#endif

    // Trigger removal of current segment at the end of the cycle
    tc->remove = 1;

    if (!nexttc) {
        tp_debug_print("no nexttc in split cycle\n");
        return TP_ERR_OK;
    }

    switch (tc->term_cond) {
        case TC_TERM_COND_TANGENT:
            nexttc->cycle_time = tp->cycleTime - tc->cycle_time;
            // In S-curve mode the next segment takes over the motion as it
            // is where this one ends, split time into the cycle: the speed
            // tpCheckEndConditionSCurve found there and the acceleration the
            // current jerk has brought it to. (Taking the state at the start
            // of the cycle loses the speed change of the split time, a one
            // cycle step in the acceleration.) A trapezoidal cycle found
            // the split without that motion: take its state as it is.
            if (GET_TRAJ_PLANNER_TYPE() == 1) {
                // Inherit acceleration, but limit to nexttc's allowed range
                // Important for line-to-arc transitions where arc has lower tangential accel
                double maxacc_next = tcGetTangentialMaxAccel(nexttc);
                if (tc->split_scurve) {
                    nexttc->currentvel = tc->term_vel;
                    nexttc->currentacc = saturate(tc->currentacc + tc->currentjerk * tc->cycle_time,
                                                  maxacc_next);
                } else {
                    nexttc->currentvel = tc->currentvel;
                    nexttc->currentacc = saturate(tc->currentacc, maxacc_next);
                }
                nexttc->currentjerk = tc->currentjerk;
                tp_debug_print("Doing tangent split (S-curve): vel=%f, acc=%f (limited by %f), jerk=%f\n",
                              nexttc->currentvel, nexttc->currentacc, maxacc_next, nexttc->currentjerk);
            } else {
                // Trapezoidal: can use term_vel (assumes instant velocity change)
                nexttc->currentvel = tc->term_vel;
                tp_debug_print("Doing tangent split (trapezoidal): vel=%f\n", nexttc->currentvel);
            }
            break;
        case TC_TERM_COND_PARABOLIC:
            break;
        case TC_TERM_COND_STOP:
            break;
        case TC_TERM_COND_EXACT:
            break;
        default:
            rtapi_print_msg(RTAPI_MSG_ERR,"unknown term cond %d in segment %d\n",
                    tc->term_cond,
                    tc->id);
    }

    // Run split cycle update with remaining time in nexttc
    // KLUDGE: use next cycle after nextc to prevent velocity dip (functions fail gracefully w/ NULL)
    int queue_dir_step = tp->reverse_run ? -1 : 1;
    TC_STRUCT *next2tc = tcqItem(&tp->queue, queue_dir_step*2);
    
    int mode = 0;
    // successor still overlaps a parabolic tc this cycle
    int next_in_overlap = tc->term_cond == TC_TERM_COND_PARABOLIC || tcBlendsIntoNext(nexttc, next2tc);
    tpUpdateCycle(tp, nexttc, next2tc, &mode, next_in_overlap);

    // Update status for the split portion
    // FIXME redundant tangent check, refactor to switch
    if (tc->cycle_time > nexttc->cycle_time && tc->term_cond == TC_TERM_COND_TANGENT) {
        //Majority of time spent in current segment
        tpToggleDIOs(tc);
        tpUpdateMovementStatus(tp, tc);
    } else {
        tpToggleDIOs(nexttc);
    }
        tpUpdateMovementStatus(tp, nexttc);

    return TP_ERR_OK;
}

STATIC int tpHandleRegularCycle(TP_STRUCT * const tp,
        TC_STRUCT * const tc,
        TC_STRUCT * const nexttc)
{
    if (tc->remove) {
        //Don't need to update since this segment is flagged for removal
        return TP_ERR_NO_ACTION;
    }
    //Run with full cycle time
    tc_debug_print("Normal cycle\n");
    tc->cycle_time = tp->cycleTime;
    
    int mode = 0;
    // half accel from the moment a parabolic successor is queued, full when alone
    if (!nexttc && tc->term_cond == TC_TERM_COND_PARABOLIC && !tp->reverse_run) {
        tpCommitLoneStop(tp, tc);
    }
    int in_overlap = tcBlendsIntoNext(tc, nexttc);
    tpUpdateCycle(tp, tc, nexttc, &mode, in_overlap);

    /* Parabolic blending */

    double v_this = 0.0, v_next = 0.0;

    // cap the blend velocity at the current requested speed (factoring in feed override)
    double target_vel_this = tpGetRealTargetVel(tp, tc);
    double target_vel_next = tpGetRealTargetVel(tp, nexttc);

    if(mode != TP_SCURVE_ACCEL_ERROR && GET_TRAJ_PLANNER_TYPE() == 1)
        tpComputeBlendSCurveVelocity(tc, nexttc, target_vel_this, target_vel_next, &v_this, &v_next, NULL);
    else
        tpComputeBlendVelocity(tc, nexttc, target_vel_this, target_vel_next, &v_this, &v_next, NULL);
    tc->blend_vel = v_this;
    if (nexttc) {
        nexttc->blend_vel = v_next;
    }

    if (nexttc && tcIsBlending(tc)) {
        tpDoParabolicBlending(tp, tc, nexttc);
    } else {
        //Update status for a normal step
        tpToggleDIOs(tc);
        tpUpdateMovementStatus(tp, tc);
    }
    return TP_ERR_OK;
}


/**
 * Calculate an updated goal position for the next timestep.
 * This is the brains of the operation. It's called every TRAJ period and is
 * expected to set tp->currentPos to the new machine position. Lots of other
 * const tp fields (depth, done, etc) have to be twiddled to communicate the
 * status; I think those are spelled out here correctly and I can't clean it up
 * without breaking the API that the TP presents to motion.
 */
int tpRunCycle(TP_STRUCT * const tp, long period)
{
    (void)period;
    //Pointers to current and next trajectory component
    TC_STRUCT *tc;
    TC_STRUCT *nexttc;

    /* Get pointers to current and relevant future segments. It's ok here if
     * future segments don't exist (NULL pointers) as we check for this later).
     */

    int queue_dir_step = tp->reverse_run ? -1 : 1;
    tc = tcqItem(&tp->queue, 0);
    nexttc = tcqItem(&tp->queue, queue_dir_step * 1);

    //Set GUI status to "zero" state
    tpUpdateInitialStatus(tp);

#ifdef TC_DEBUG
    //Hack debug output for timesteps
    // NOTE: need to track every timestep, even those where the trajectory planner is idle
    static double time_elapsed = 0;
    time_elapsed+=tp->cycleTime;
#endif

    //If we have a NULL pointer, then the queue must be empty, so we're done.
    if(!tc) {
        tpHandleEmptyQueue(tp);
        return TP_ERR_WAITING;
    }

    tc_debug_print("-------------------\n");


    /* If the queue empties enough, assume that the program is near the end.
     * This forces the last segment to be "finalized" to let the optimizer run.*/
    /*tpHandleLowQueue(tp);*/

    /* If we're aborting or pausing and the velocity has reached zero, then we
     * don't need additional planning and can abort here. */
    if (tpHandleAbort(tp, tc, nexttc) == TP_ERR_STOPPED) {
        return TP_ERR_STOPPED;
    }

    //Return early if we have a reason to wait (i.e. not ready for motion)
    if (tpCheckAtSpeed(tp, tc) != TP_ERR_OK){
        return TP_ERR_WAITING;
    }

    int res_activate = tpActivateSegment(tp, tc);
    if (res_activate != TP_ERR_OK ) {
        return res_activate;
    }

    // Preprocess rigid tap move (handles threading direction reversals)
    if (tc->motion_type == TC_RIGIDTAP) {
        tpUpdateRigidTapState(tp, tc);
    }

    /** If synchronized with spindle, calculate requested velocity to track
     * spindle motion.*/
    switch (tc->synchronized) {
        case TC_SYNC_NONE:
            emcmotStatus->spindleSync = 0;
            break;
        case TC_SYNC_VELOCITY:
            tp_debug_print("sync velocity\n");
            tpSyncVelocityMode(tp, tc, nexttc);
            break;
        case TC_SYNC_POSITION:
            tp_debug_print("sync position\n");
            tpSyncPositionMode(tp, tc, nexttc);
            break;
        default:
            tp_debug_print("unrecognized spindle sync state!\n");
            break;
    }

#ifdef TC_DEBUG
    EmcPose pos_before = tp->currentPos;
#endif


    tcClearFlags(tc);
    tcClearFlags(nexttc);
    // Update the current tc
    if (tc->splitting) {
        tpHandleSplitCycle(tp, tc, nexttc);
    } else {
        tpHandleRegularCycle(tp, tc, nexttc);
    }

#ifdef TC_DEBUG
    double mag;
    EmcPose disp;
    emcPoseSub(&tp->currentPos, &pos_before, &disp);
    emcPoseMagnitude(&disp, &mag);
    tc_debug_print("time: %.12e total movement = %.12e vel = %.12e\n",
            time_elapsed,
            mag, emcmotStatus->current_vel);

    tc_debug_print("tp_displacement = %.12e %.12e %.12e time = %.12e\n",
            disp.tran.x,
            disp.tran.y,
            disp.tran.z,
            time_elapsed);
#endif

    // If TC is complete, remove it from the queue.
    if (tc->remove) {
        tpCompleteSegment(tp, tc);
    }

    return TP_ERR_OK;
}

int tpSetSpindleSync(TP_STRUCT * const tp, int spindle, double sync, int mode, double angular_offset_degrees) {
    if(sync) {
        if (mode) {
            tp->synchronized = TC_SYNC_VELOCITY;
        } else {
            tp->synchronized = TC_SYNC_POSITION;
        }
        tp->uu_per_rev = sync;
        tp->spindle.spindle_num = spindle;
        /* the offset is a direction-less angle past the index, so take the
         * magnitude -- the interpreter does the same with a negative D word,
         * and this keeps the guarantee for any other caller of this API */
        tp->spindle.pending_offset = fabs(angular_offset_degrees) / 360.0;
        /* each synced move may report again */
        tp->spindle.overrun_reported = 0;
        tp->spindle.overrun_cycles = 0;
    } else {
        tp->synchronized = 0;
        tp->spindle.pending_offset = 0.0;
    }

    return TP_ERR_OK;
}

int tpPause(TP_STRUCT * const tp)
{
    if (0 == tp) {
        return TP_ERR_FAIL;
    }
    tp->pausing = 1;
    return TP_ERR_OK;
}

int tpResume(TP_STRUCT * const tp)
{
    if (0 == tp) {
        return TP_ERR_FAIL;
    }
    tp->pausing = 0;
    return TP_ERR_OK;
}

int tpAbort(TP_STRUCT * const tp)
{
    if (0 == tp) {
        return TP_ERR_FAIL;
    }

    if (!tp->aborting) {
        /* const to abort, signal a pause and set our abort flag */
        tpPause(tp);
        tp->aborting = 1;
    }
    return tpClearDIOs(tp); //clears out any already cached DIOs
}

int tpGetMotionType(TP_STRUCT * const tp)
{
    return tp->motionType;
}

int tpGetPos(TP_STRUCT const * const tp, EmcPose * const pos)
{

    if (0 == tp) {
        ZERO_EMC_POSE((*pos));
        return TP_ERR_FAIL;
    } else {
        *pos = tp->currentPos;
    }

    return TP_ERR_OK;
}

int tpGetGoalPos(TP_STRUCT const * const tp, EmcPose * const pos)
{
    if (0 == tp) {
        ZERO_EMC_POSE((*pos));
        return TP_ERR_FAIL;
    }
    *pos = tp->goalPos;
    return TP_ERR_OK;
}

/**
 * The joints the active segment commands, when it is a joint interpolated
 * one: the servo thread takes these instead of inverting the position.
 * Returns the joint count, or 0 when the active segment is any other kind.
 */
int tpGetJointPos(TP_STRUCT const * const tp, double * const joints)
{
    TC_STRUCT const *tc;

    if (!tp || !joints) { return 0; }
    tc = tcqItem((TC_QUEUE_STRUCT *)&tp->queue, 0);
    if (!tc || !tc->active) { return 0; }
    return tcGetJointPos(tc, joints);
}

/**
 * The pose the active segment is at, when it is a line on another
 * kinematics type and between its ends: the servo thread solves the
 * joints there with that type's inverse, seeded from tpGetJointPos().
 * Returns the type, or -1.
 */
int tpGetJointPath(TP_STRUCT const * const tp, EmcPose * const pose)
{
    TC_STRUCT const *tc;

    if (!tp || !pose) { return -1; }
    tc = tcqItem((TC_QUEUE_STRUCT *)&tp->queue, 0);
    if (!tc || !tc->active) { return -1; }
    return tcGetJointPath(tc, pose);
}

/**
 * The joints the servo thread solved for the active segment's pose, kept
 * on it: the next cycle's seed, and where an abort holds the joints.
 */
void tpSetJointPos(TP_STRUCT * const tp, const double * const joints)
{
    TC_STRUCT *tc;
    PmJointLine *jl;
    int i;

    if (!tp || !joints) { return; }
    tc = tcqItem(&tp->queue, 0);
    if (!tc || !tc->active || tc->motion_type != TC_JOINT) { return; }
    jl = &tc->coords.joint;
    for (i = 0; i < jl->num_joints; i++) { jl->now[i] = joints[i]; }
    jl->now_valid = 1;
}

/**
 * The joints a line steered through a pole puts where they are now: the
 * servo thread sets them, takes the tool direction they give from the
 * forward kinematics and inverts the planner's tip with it.  Returns how
 * many, 0 when the segment at the head of the queue is no such line.
 */
int tpGetSteer(TP_STRUCT const * const tp, int * const joint, double * const at)
{
    TC_STRUCT const *tc;
    double f;
    int i;

    if (!tp || !joint || !at) { return 0; }
    tc = tcqItem((TC_QUEUE_STRUCT *)&tp->queue, 0);
    if (!tc || tc->motion_type != TC_LINEAR || !tc->steer_n) { return 0; }
    f = tcLineFraction(tc, tc->progress);
    if (f < 0.0) { f = 0.0; }
    if (f > 1.0) { f = 1.0; }
    for (i = 0; i < tc->steer_n; i++) {
        joint[i] = tc->steer_joint[i];
        at[i] = tc->steer_from[i] + f * (tc->steer_to[i] - tc->steer_from[i]);
    }
    return tc->steer_n;
}

/**
 * The end joints of a joint interpolated segment that completed this
 * cycle, once: the seed for the servo thread's inverse of the position the
 * planner is now at, which is that segment's end and whatever a following
 * segment added in the rest of the cycle.  Returns 1 and fills the joints,
 * or 0.
 */
int tpTakeJointEnd(TP_STRUCT * const tp, double * const joints)
{
    int i;

    if (!tp || !joints || !tp->joint_end_valid) { return 0; }
    for (i = 0; i < EMCMOT_MAX_JOINTS; i++) { joints[i] = tp->joint_end[i]; }
    tp->joint_end_valid = 0;
    return 1;
}

/**
 * How many joint interpolated segments the queue holds, active one
 * included.  An external offset cannot ride on one, so its planning waits
 * while any is queued.
 */
int tpJointSegmentsQueued(TP_STRUCT const * const tp)
{
    return tp ? tp->joint_segments_queued : 0;
}

/**
 * Where the queue ends in joint space, if the last segment queued was a
 * joint interpolated one.  Returns 1 and fills the joints, or 0 when the
 * answer is the inverse of the goal position.
 */
int tpGetQueueEndJoints(TP_STRUCT const * const tp, double * const joints)
{
    int i;

    if (!tp || !joints || !tp->queue_end_joints_valid) { return 0; }
    for (i = 0; i < EMCMOT_MAX_JOINTS; i++) { joints[i] = tp->queue_end_joints[i]; }
    return 1;
}

/**
 * A joint interpolated segment at the head of the queue that has not run:
 * fills its start and end joints and the pose it was planned to start
 * from, and returns the joint count; 0 for anything else.
 */
int tpPeekJointStart(TP_STRUCT const * const tp, double * const start,
        double * const end, EmcPose * const world_start)
{
    TC_STRUCT const *tc;
    const PmJointLine *jl;
    int i;

    if (!tp || !start || !end || !world_start || tp->aborting || tp->reverse_run) { return 0; }
    tc = tcqItem((TC_QUEUE_STRUCT *)&tp->queue, 0);
    // a finished segment kept for reverse run is inactive too; a line on
    // another type starts where the interpreter solved it, and motion
    // refused it at the queue if the joints did not give that
    if (!tc || tc->active || tc->motion_type != TC_JOINT
        || tc->coords.joint.path_type >= 0
        || tc->progress != 0.0 || tc->currentvel != 0.0) {
        return 0;
    }
    jl = &tc->coords.joint;
    for (i = 0; i < jl->num_joints; i++) {
        start[i] = jl->start[i];
        end[i] = jl->end[i];
    }
    *world_start = jl->world_start;
    return jl->num_joints;
}

/**
 * Start the joint interpolated segment at the head of the queue from other
 * joints, with rates for the new length.  It has not run and is entered
 * from rest, so nothing before or after it changes.
 */
int tpRebaseJointStart(TP_STRUCT * const tp, const double *start,
        EmcPose world_start, double vel, double ini_maxvel, double acc,
        double ini_maxjerk)
{
    TC_STRUCT *tc;
    PmJointLine *jl;
    double length = 0.0;
    int i;

    if (!tp || !start) { return TP_ERR_MISSING_INPUT; }
    tc = tcqItem(&tp->queue, 0);
    if (!tc || tc->active || tc->motion_type != TC_JOINT || tp->reverse_run
        || tc->coords.joint.path_type >= 0
        || tc->progress != 0.0 || tc->currentvel != 0.0) {
        return TP_ERR_FAIL;
    }
    jl = &tc->coords.joint;
    for (i = 0; i < jl->num_joints; i++) {
        jl->start[i] = start[i];
        length += (jl->end[i] - start[i]) * (jl->end[i] - start[i]);
    }
    jl->world_start = world_start;
    tc->target = pmSqrt(length);
    tc->nominal_length = tc->target;
    tc->progress = 0.0;
    // a feed asked for a time: keep it, the limits still cap it
    if (jl->seconds > 0.0 && tc->target / jl->seconds < vel) { vel = tc->target / jl->seconds; }
    tcSetupMotion(tc, vel, ini_maxvel, acc, ini_maxjerk);
    tcJointChordScale(tc);
    tcClampVelocityByLength(tc);
    return TP_ERR_OK;
}

int tpIsDone(TP_STRUCT * const tp)
{
    if (0 == tp) {
        return TP_ERR_OK;
    }

    return tp->done;
}

int tpQueueDepth(TP_STRUCT * const tp)
{
    if (0 == tp) {
        return TP_ERR_OK;
    }

    return tp->depth;
}

int tpActiveDepth(TP_STRUCT * const tp)
{
    if (0 == tp) {
        return TP_ERR_OK;
    }

    return tp->activeDepth;
}

int tpSetAout(TP_STRUCT * const tp, unsigned char index, double start, double end) {
    (void)end;
    if (0 == tp) {
        return TP_ERR_FAIL;
    }
    tp->syncdio.anychanged = 1; //something has changed
    tp->syncdio.aio_mask |= (1 << index);
    tp->syncdio.aios[index] = start;
    return TP_ERR_OK;
}

int tpSetDout(TP_STRUCT * const tp, int index, unsigned char start, unsigned char end) {
    (void)end;
    if (0 == tp) {
        return TP_ERR_FAIL;
    }
    tp->syncdio.anychanged = 1; //something has changed
    tp->syncdio.dio_mask |= (1 << index);
    if (start > 0)
        tp->syncdio.dios[index] = 1; // the end value can't be set from canon currently, and has the same value as start
    else
        tp->syncdio.dios[index] = -1;
    return TP_ERR_OK;
}

int tpSetRunDir(TP_STRUCT * const tp, tc_direction_t dir)
{
    // Can't change direction while moving
    if (tpIsMoving(tp)) {
        return TP_ERR_FAIL;
    }

    switch (dir) {
        case TC_DIR_FORWARD:
        case TC_DIR_REVERSE:
            tp->reverse_run = dir;
            return TP_ERR_OK;
        default:
            rtapi_print_msg(RTAPI_MSG_ERR,"Invalid direction flag in SetRunDir");
            return TP_ERR_FAIL;
    }
}

int tpIsMoving(TP_STRUCT const * const tp)
{

    //TODO may be better to explicitly check velocities on the first 2 segments, but this is messy
    if (emcmotStatus->current_vel >= TP_VEL_EPSILON ) {
        tp_debug_print("TP moving, current_vel = %.16g\n", emcmotStatus->current_vel);
        return true;
    } else if (tp->spindle.waiting_for_index != MOTION_INVALID_ID || tp->spindle.waiting_for_atspeed != MOTION_INVALID_ID) {
        tp_debug_print("TP moving, waiting for index or atspeed\n");
        return true;
    }
    return false;
}

// api: functions called by motion:
EXPORT_SYMBOL(tpMotFunctions);
EXPORT_SYMBOL(tpMotData);

EXPORT_SYMBOL(tpAbort);
EXPORT_SYMBOL(tpActiveDepth);
EXPORT_SYMBOL(tpAddCircle);
EXPORT_SYMBOL(tpAddLine);
EXPORT_SYMBOL(tpAddJointLine);
EXPORT_SYMBOL(tpGetGoalPos);
EXPORT_SYMBOL(tpGetJointPos);
EXPORT_SYMBOL(tpGetJointPath);
EXPORT_SYMBOL(tpSetJointPos);
EXPORT_SYMBOL(tpGetSteer);
EXPORT_SYMBOL(tpPeekJointStart);
EXPORT_SYMBOL(tpRebaseJointStart);
EXPORT_SYMBOL(tpTakeJointEnd);
EXPORT_SYMBOL(tpJointSegmentsQueued);
EXPORT_SYMBOL(tpGetQueueEndJoints);
EXPORT_SYMBOL(tpAddRigidTap);
EXPORT_SYMBOL(tpClear);
EXPORT_SYMBOL(tpCreate);
EXPORT_SYMBOL(tpGetExecId);
EXPORT_SYMBOL(tpGetExecTag);
EXPORT_SYMBOL(tpGetMotionType);
EXPORT_SYMBOL(tpGetPos);
EXPORT_SYMBOL(tpIsDone);
EXPORT_SYMBOL(tpPause);
EXPORT_SYMBOL(tpQueueDepth);
EXPORT_SYMBOL(tpResume);
EXPORT_SYMBOL(tpRunCycle);
EXPORT_SYMBOL(tpSetAmax);
EXPORT_SYMBOL(tpSetAout);
EXPORT_SYMBOL(tpSetCycleTime);
EXPORT_SYMBOL(tpSetDout);
EXPORT_SYMBOL(tpSetId);
EXPORT_SYMBOL(tpSetPos);
EXPORT_SYMBOL(tpSetRunDir);
EXPORT_SYMBOL(tpSetSpindleSync);
EXPORT_SYMBOL(tpSetTermCond);
EXPORT_SYMBOL(tpSetVlimit);
EXPORT_SYMBOL(tpSetVmax);

EXPORT_SYMBOL(tcqFull);
