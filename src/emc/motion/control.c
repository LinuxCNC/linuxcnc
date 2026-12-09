/********************************************************************
* Description: control.c
*   emcmotController() is the main loop running at the servo cycle
*   rate. All state logic and trajectory calcs are called from here.
*
*   Derived from a work by Fred Proctor & Will Shackleford
*
* Author:
* License: GPL Version 2
* Created on:
* System: Linux
*
* Copyright (c) 2004 All rights reserved.
********************************************************************/

#define SWITCHKINS_DEBUG
#undef  SWITCHKINS_DEBUG

#ifdef SWITCHKINS_DEBUG
#include <stdio.h>  // rtpreempt only, consolidate to stderr
#endif

#include <rtapi.h>
#include <rtapi_math.h>
#include <hal.h>
#include <posemath.h>
#include <kinematics.h>  //for kinematicsSwitchable()
#include <motion_types.h>

#include "../tp/tp.h"
#include "simple_tp.h"
#include "motion.h"
#include "mot_priv.h"
#include "homing.h"
#include "axis.h"
#include <nml_intf/state_tag.h>

// Mark strings for translation, but defer translation to userspace
#define _(s) (s)

static int    ext_offset_teleop_limit = 0;
static int    ext_offset_coord_limit  = 0;
static bool   coord_cubic_active = 0;
static int    switchkins_type = 0;
/* kinematics flags */
KINEMATICS_FORWARD_FLAGS fflags = 0;
KINEMATICS_INVERSE_FLAGS iflags = 0;

// old modules export no kinematicsJacobian; a jog on them is bounded by
// the axis limits alone, as before
#pragma weak kinematicsJacobian
// nor the frames; the status then reports none and a GUI keeps its own
// idea of the tool orientation
#pragma weak kinematicsToolFrame
#pragma weak kinematicsWorkFrame
// and only modules built on switchkins.c those of another type, and its
// forward
#pragma weak kinematicsToolFrameOf
#pragma weak kinematicsWorkFrameOf
#pragma weak kinematicsForwardOf
#pragma weak kinematicsInverseOf

/*! \todo FIXME - debugging - uncomment the following line to log changes in
   JOINT_FLAG and MOTION_FLAG */
// #define WATCH_FLAGS 1


/***********************************************************************
*                  LOCAL VARIABLE DECLARATIONS                         *
************************************************************************/

/* the (nominal) period the last time the motion handler was invoked */
static rtapi_uint last_period = 0;

/* servo cycle time */
static double servo_period;

extern struct emcmot_status_t *emcmotStatus;

// *pcmd_p[0] is shorthand for emcmotStatus->carte_pos_cmd.tran.x
// *pcmd_p[1] is shorthand for emcmotStatus->carte_pos_cmd.tran.y
//  etc.
static double *pcmd_p[EMCMOT_MAX_AXIS];

/* spindle override held while SS_LOCKED, see process_inputs */
static double locked_spindle_scale[EMCMOT_MAX_SPINDLES];
static unsigned char prev_enables = 0;

/***********************************************************************
*                      LOCAL FUNCTION PROTOTYPES                       *
************************************************************************/

/* the following functions are called (in this order) by the main
   controller function.  They are an attempt to break the huge
   function (originally 1600 lines) into something a little easier
   to understand.
*/

/* 'process_inputs()' is responsible for reading hardware input
   signals (from the HAL) and doing basic processing on them.  In
   the case of position feedback, that means removing backlash or
   screw error comp and calculating the following error.  For
   switches, it means debouncing them and setting flags in the
   emcmotStatus structure.
*/
static void process_inputs(void);

/* 'joint_jog_abort_all()' if either jog-stop or jog-stop-immediate
   become True while jogging then the jog will abort.
   jog-stop will stop the active jog following the associated
   acceleration values.
   jog-stop-immediate will immediately stop jogging (potentially
   causing joint following errors).
*/
static void joint_jog_abort_all(bool immediate);

/* 'do forward kins()' takes the position feedback in joint coords
   and applies the forward kinematics to it to generate feedback
   in Cartesean coordinates.  It has code to handle machines that
   don't have forward kins, and other special cases, such as when
   the joints have not been homed.
*/
static void do_forward_kins(void);

/* probe inputs need to be handled after forward kins are run, since
   cartesian feedback position is latched when the probe fires, and it
   should be based on the feedback read in on this servo cycle.
*/
static void process_probe_inputs(void);

/* 'check_for_faults()' is responsible for detecting fault conditions
   such as limit switches, amp faults, following error, etc.  It only
   checks active axes.  It is also responsible for generating an error
   message.  (Later, once I understand the cmd/status/error interface
   better, it will probably generate error codes that can be passed
   up the architecture toward the GUI - printing error messages
   directly seems a little messy)
*/
static void check_for_faults(void);

/* 'set_operating_mode()' handles transitions between the operating
   modes, which are free, coordinated, and teleop.  This stuff needs
   to be better documented.  It is basically a state machine, with
   a current state, a desired state, and rules determining when the
   state can change.  It should be rewritten as such, but for now
   it consists of code copied exactly from emc1.
*/
static void set_operating_mode(void);

/* 'handle_jjogwheels()' reads jogwheels, decides if they should be
   enabled, and if so, changes the free mode planner's target position
   when the jogwheel(s) turn.
*/
static void handle_jjogwheels(void);

/* 'do_homing_sequence()' decides what, if anything, needs to be done
    related to multi-joint homing.

   no prototype here, implemented in homing.c, proto in mot_priv.h
*/

/* 'do_homing()' looks at the home_state field of each joint struct
    to decide what, if anything, needs to be done related to homing
    the joint.  Homing is implemented as a state machine, the exact
    sequence of states depends on the machine configuration.  It
    can be as simple as immediately setting the current position to
    zero, or a it can be a multi-step process (find switch, set
    approximate zero, back off switch, find index, set final zero,
    rapid to home position), or anywhere in between.

   no prototype here, implemented in homing.c, proto in mot_priv.h
*/

/* 'get_pos_cmds()' generates the position setpoints.  This includes
   calling the trajectory planner and interpolating its outputs.
*/
static void get_pos_cmds(long period);

/* 'compute_screw_comp()' is responsible for calculating backlash and
   lead screw error compensation.  (Leadscrew error compensation is
   a more sophisticated version that includes backlash comp.)  It uses
   the velocity in emcmotStatus->joint_vel_cmd to determine which way
   each joint is moving, and the position in emcmotStatus->joint_pos_cmd
   to determine where the joint is at.  That information is used to
   create the compensation value that is added to the joint_pos_cmd
   to create motor_pos_cmd, and is subtracted from motor_pos_fb to
   get joint_pos_fb.  (This function does not add or subtract the
   compensation value, it only computes it.)  The basic compensation
   value is in backlash_corr, however has makes step changes when
   the direction reverses.  backlash_filt is a ramped version, and
   that is the one that is later added/subtracted from the position.
*/
static void compute_screw_comp(void);

/* 'output_to_hal()' writes the handles the final stages of the
   control function.  It applies screw comp and writes the
   final motor position to the HAL (which routes it to the PID
   loop).  It also drives other HAL outputs, and it writes a
   number of internal variables to HAL parameters so they can
   be observed with halscope and halmeter.
*/
static void output_to_hal(void);

/* 'update_status()' copies assorted status information to shared
   memory (the emcmotStatus structure) so that it is available to
   higher level code.
*/
static void update_status(void);

static void handle_kinematicsSwitch(void);
static int reanchor_pose(const double *joint_pos, EmcPose *at);

/***********************************************************************
*                        PUBLIC FUNCTION CODE                          *
************************************************************************/

/*
  emcmotController() runs the trajectory and interpolation calculations
  each control cycle

  This function gets called at regular intervals - therefore it does NOT
  have a loop within it!

  Inactive axes are still calculated, but the PIDs are inhibited and
  the amp enable/disable are inhibited
  */
void emcmotController(void *arg, long period)
{
    (void)arg;
    static int do_once = 1;
    if (do_once) {
        pcmd_p[0] = &(emcmotStatus->carte_pos_cmd.tran.x);
        pcmd_p[1] = &(emcmotStatus->carte_pos_cmd.tran.y);
        pcmd_p[2] = &(emcmotStatus->carte_pos_cmd.tran.z);
        pcmd_p[3] = &(emcmotStatus->carte_pos_cmd.a);
        pcmd_p[4] = &(emcmotStatus->carte_pos_cmd.b);
        pcmd_p[5] = &(emcmotStatus->carte_pos_cmd.c);
        pcmd_p[6] = &(emcmotStatus->carte_pos_cmd.u);
        pcmd_p[7] = &(emcmotStatus->carte_pos_cmd.v);
        pcmd_p[8] = &(emcmotStatus->carte_pos_cmd.w);
        do_once = 0;
    }

    static long long int last = 0;

    long long int now = rtapi_get_time();
    rtapi_sint this_run = (rtapi_sint)(now - last);
    hal_set_uint(emcmot_hal_data->last_period, this_run);

    // we need this for next time
    last = now;


    /* calculate servo period as a double - period is in integer nsec */
    servo_period = period * 0.000000001;

    /* increment head count to indicate work in progress */
    rtapi_seqlock_write_begin(&emcmotStatus->head);
    rtapi_seqlock_write_begin(&emcmotInternal->head);

    if((rtapi_uint)period != last_period) {
        emcmotSetCycleTime(period);
        last_period = period;
    }

    /* here begins the core of the controller */

    read_homing_in_pins(ALL_JOINTS);
    handle_kinematicsSwitch();
    process_inputs();
    do_forward_kins();
    process_probe_inputs();
    check_for_faults();
    set_operating_mode();
    if (!hal_get_bool(emcmot_hal_data->jog_inhibit)) {
        handle_jjogwheels();
    }
    if (!emcmotStatus->on_soft_limit && !hal_get_bool(emcmot_hal_data->jog_inhibit)) {  // change from teleop to move off joint soft limit
        axis_handle_jogwheels(GET_MOTION_TELEOP_FLAG(), GET_MOTION_ENABLE_FLAG(), get_homing_is_active());
    }
    if (   (emcmotStatus->motion_state == EMCMOT_MOTION_FREE)
        && do_homing()) {
        switch_to_teleop_mode();
    }

    /* PLANNER_SWITCH_DEFER (reversible): apply a latched PLANNER_TYPE switch once the
     * coordinated queue has gone idle. No-op unless a switch is pending + motion idle. */
    emcmotApplyPendingPlannerType();

    get_pos_cmds(period);
    compute_screw_comp();
    hal_set_bool(emcmot_hal_data->eoffset_active, axis_plan_external_offsets(servo_period, GET_MOTION_ENABLE_FLAG(), get_allhomed()));
    output_to_hal();
    write_homing_out_pins(ALL_JOINTS);
    update_status();
    /* here ends the core of the controller */
    emcmotStatus->heartbeat++;
    /* set tail to head, to indicate work complete */
    rtapi_seqlock_write_end(&emcmotStatus->tail, &emcmotStatus->head);
    rtapi_seqlock_write_end(&emcmotInternal->tail, &emcmotInternal->head);
/* end of controller function */
}

/***********************************************************************
*                         LOCAL FUNCTION CODE                          *
************************************************************************/
/* The prototypes and documentation for these functions are located
   at the top of the file in the section called "local function
   prototypes"
*/

static bool joint_jog_is_active(void) {
    int jno;
    for (jno = 0; jno < EMCMOT_MAX_JOINTS; jno++) {
        if ( (&joints[jno])->kb_jjog_active || (&joints[jno])->wheel_jjog_active) {
            return 1;
        }
    }
    return 0;
}

static void handle_kinematicsSwitch(void) {
    int joint_num;
    int hal_switchkins_type = 0;
    static int prev_hal_switchkins_type = 0;
    static int said_hal_is_deprecated = 0;
    int requested_type;

    if (!kinematicsSwitchable()) return;

    /* Two things can ask for a kinematics: G12.1/G13.1, and the
       motion.switchkins-type pin.  Both are taken on their edge, so that
       whichever asked most recently wins.  Writing the pin here instead
       would not work: configs source it from an analog output, which
       would put its own value back on the next servo cycle. */
    hal_switchkins_type = (int)hal_get_real(emcmot_hal_data->switchkins_type);
    requested_type      = switchkins_type;

    if (emcmotStatus->switchkins_seq != emcmotConfig->switchkins_seq) {
        requested_type         = emcmotConfig->switchkins_type;
        emcmotStatus->switchkins_seq = emcmotConfig->switchkins_seq;
    } else if (hal_switchkins_type != prev_hal_switchkins_type) {
        requested_type = hal_switchkins_type;
        /* Once per session.  The pin cannot become the general way to
           switch: the interpreter does not see it, so a program is read,
           its limits checked and its path looked ahead in whatever
           kinematics the interpreter last knew about. */
        if (!said_hal_is_deprecated) {
            said_hal_is_deprecated = 1;
            reportError(_("motion.switchkins-type is deprecated, use G12.1 and"
                          " G13.1.  Switching kinematics from HAL is invisible"
                          " to the interpreter, so limits and look ahead go on"
                          " using the kinematics it last knew about."));
        }
    }
    prev_hal_switchkins_type = hal_switchkins_type;

    hal_set_real(emcmot_hal_data->kins_type, (double)switchkins_type);
    emcmotStatus->switchkins_type = switchkins_type;
    if (switchkins_type == requested_type) return;

    emcmot_joint_t *jointKinsSwitch;
    double joint_posKinsSwitch[EMCMOT_MAX_JOINTS] = {0,};
    /* the joints where the planner has put them: pos_cmd is the cubic
       interpolation behind it, still a few servo cycles short of the end
       of a move motion reports done, and a pose read off it would hold
       the joints there */
    for (joint_num = 0; joint_num < emcmotConfig->numJoints; joint_num++) {
        jointKinsSwitch = &joints[joint_num];
        joint_posKinsSwitch[joint_num] = jointKinsSwitch->coarse_pos;
    }

    /* a module refuses a type it does not provide and goes on running the
       one it has, so nothing is recorded until the switch has happened */
    if (kinematicsSwitch(requested_type)) {
        rtapi_print_msg(RTAPI_MSG_ERR,"kinematicsSwitch() FAIL<%d>\n",
                        requested_type);
        reportError(_("kinematics type %d is not provided by this module,"
                      " type %d is still in force"),
                    requested_type, switchkins_type);
        SET_MOTION_ERROR_FLAG(1);  // abort
        return; // the kinematics in force is unchanged
    }

#ifdef SWITCHKINS_DEBUG
    double beforePose[EMCMOT_MAX_AXIS];
    int anum;
    for (anum = 0; anum < EMCMOT_MAX_AXIS; anum++) {
        beforePose[anum] = *pcmd_p[anum];
    }
#endif
    /* the joints stay where they are, so a kinematics whose forward cannot
       solve them is one the machine cannot run in from here: put the old
       one back, or the inverse would run the joints to wherever the pose
       we know lands in the new one */
    EmcPose poseKinsSwitch;
    if (reanchor_pose(joint_posKinsSwitch, &poseKinsSwitch) != 0) {
        kinematicsSwitch(switchkins_type);
        reportError(_("kinematicsForward failed for kinematics type %d,"
                      " type %d is still in force"),
                    requested_type, switchkins_type);
        SET_MOTION_ERROR_FLAG(1);  // abort
        return; // the kinematics in force and the position are unchanged
    }
    /* the feedback's last pose is in the old kinematics: start the
       feedback's forward from the new pose, joints are within ferror */
    emcmotStatus->carte_pos_fb = poseKinsSwitch;

    switchkins_type = requested_type;
    hal_set_real(emcmot_hal_data->kins_type, (double)switchkins_type);
    emcmotStatus->switchkins_type = switchkins_type;
#ifdef SWITCHKINS_DEBUG
    fprintf(stderr,"kswitch type=%d (%s:%d)\n",switchkins_type,__FUNCTION__,__LINE__);
    for (anum = 0; anum < EMCMOT_MAX_AXIS; anum++) {
        fprintf(stderr,"anum=%d before:%8.3g after:%8.3g delta=%8.3g\n"
               ,anum,beforePose[anum],*pcmd_p[anum],*pcmd_p[anum]-beforePose[anum]);
    }
#endif
} //handle_kinematicsSwitch()

/* The point re-read from the joints, for when what the joints mean has
   changed without the joints moving: a kinematics switch, or a tool
   offset the module applies.  The pose they put the tool at is the new
   commanded point, the external offsets taken off it, and the planner
   is moved onto it.  A forward that fails leaves the point alone.
   The pose with the external offsets still on it is returned in at. */
static int reanchor_pose(const double *joint_pos, EmcPose *at)
{
    KINEMATICS_FORWARD_FLAGS tmpFFlags = fflags;
    KINEMATICS_INVERSE_FLAGS tmpIFlags = iflags;
    EmcPose pose = emcmotStatus->carte_pos_cmd;

    if (kinematicsForward(joint_pos, &pose, &tmpFFlags, &tmpIFlags) != 0) {
        return -1;
    }
    emcmotStatus->carte_pos_cmd = pose;
    if (at) { *at = pose; }
    axis_apply_ext_offsets_to_carte_pos(-1, pcmd_p);
    tpSetPos(&emcmotInternal->coord_tp, &emcmotStatus->carte_pos_cmd);
    return 0;
}

static void process_inputs(void)
{
    int joint_num, spindle_num;
    double abs_ferror, scale;
    joint_hal_t *joint_data;
    emcmot_joint_t *joint;
    unsigned char enables;
    /* read spindle angle (for threading, etc) */
    for (spindle_num = 0; spindle_num < emcmotConfig->numSpindles; spindle_num++){
		emcmotStatus->spindle_status[spindle_num].spindleRevs =
				hal_get_real(emcmot_hal_data->spindle[spindle_num].spindle_revs);
		emcmotStatus->spindle_status[spindle_num].spindleSpeedIn =
				hal_get_real(emcmot_hal_data->spindle[spindle_num].spindle_speed_in);
		emcmotStatus->spindle_status[spindle_num].at_speed =
				hal_get_bool(emcmot_hal_data->spindle[spindle_num].spindle_is_atspeed);
    }
    /* compute net feed and spindle scale factors */
    if ( emcmotStatus->motion_state == EMCMOT_MOTION_COORD ) {
	/* use the enables that were queued with the current move */
	enables = emcmotStatus->enables_queued;
    } else {
	/* use the enables that are in effect right now */
	enables = emcmotStatus->enables_new;
    }
    /* Latch as the first locked move starts, so every pass of a G76 cycle
       cuts at one speed.  Capped at 1.0: the pitch check used the programmed
       speed. */
    if ( (enables & SS_LOCKED) && !(prev_enables & SS_LOCKED) ) {
	for (spindle_num = 0; spindle_num < emcmotConfig->numSpindles; spindle_num++) {
	    double s = emcmotStatus->spindle_status[spindle_num].scale;
	    locked_spindle_scale[spindle_num] = s < 1.0 ? s : 1.0;
	}
    }
    prev_enables = enables;
    /* feed scaling first:  feed_scale, adaptive_feed, and feed_hold */
    scale = 1.0;
    if (   (emcmotStatus->motion_state != EMCMOT_MOTION_FREE)
        && (enables & FS_ENABLED) ) {
        if (emcmotStatus->motionType == EMC_MOTION_TYPE_TRAVERSE) {
            scale *= emcmotStatus->rapid_scale;
        } else {
            scale *= emcmotStatus->feed_scale;
        }
    }
    if ( enables & AF_ENABLED ) {
        /* read and clamp adaptive feed HAL pin */
        double adaptive_feed_in = hal_get_real(emcmot_hal_data->adaptive_feed);
        // Clip range to +/- MAX_FEED_OVERRIDE from the [DISPLAY] section of the ini file
        if (adaptive_feed_in > emcmotConfig->maxFeedScale) {
            adaptive_feed_in = emcmotConfig->maxFeedScale;
        } else if (adaptive_feed_in < -emcmotConfig->maxFeedScale) {
            adaptive_feed_in = -emcmotConfig->maxFeedScale;
        }
        // Handle case of negative adaptive feed
        // Actual scale factor is always positive by default
        double adaptive_feed_out = fabs(adaptive_feed_in);
        // Case 1: positive to negative direction change
        if ( adaptive_feed_in < 0.0 && emcmotInternal->coord_tp.reverse_run == TC_DIR_FORWARD) {
            // User commands feed in reverse direction, but we're not running in reverse yet
            if (tpSetRunDir(&emcmotInternal->coord_tp, TC_DIR_REVERSE) != TP_ERR_OK) {
                // Need to decelerate to a stop first
                adaptive_feed_out = 0.0;
            }
        } else if (adaptive_feed_in > 0.0 && emcmotInternal->coord_tp.reverse_run == TC_DIR_REVERSE ) {
            // User commands feed in forward direction, but we're running in reverse
            if (tpSetRunDir(&emcmotInternal->coord_tp, TC_DIR_FORWARD) != TP_ERR_OK) {
                // Need to decelerate to a stop first
                adaptive_feed_out = 0.0;
            }
        }
        //Otherwise, if direction and sign match, we're ok
        scale *= adaptive_feed_out;
    }
    if ( enables & FH_ENABLED ) {
	/* read feed hold HAL pin */
	if ( hal_get_bool(emcmot_hal_data->feed_hold) ) {
	    scale = 0;
	}
    }
    /*non maskable (except during spinndle synch move) feed hold inhibit pin */
	if ( enables & hal_get_bool(emcmot_hal_data->feed_inhibit) ) {
	    scale = 0;
	}
    /* save the resulting combined scale factor */
    emcmotStatus->net_feed_scale = scale;

    /* now do spindle scaling */
    for (spindle_num=0; spindle_num < emcmotConfig->numSpindles; spindle_num++){
		scale = 1.0;
		if ( enables & SS_ENABLED ) {
			scale *= (enables & SS_LOCKED)
				? locked_spindle_scale[spindle_num]
				: emcmotStatus->spindle_status[spindle_num].scale;
		}
		/*non maskable (except during spindle synch move) spindle inhibit pin */
		if ( enables & hal_get_bool(emcmot_hal_data->spindle[spindle_num].spindle_inhibit) ) {
			scale = 0;
		}
		/* save the resulting combined scale factor */
		emcmotStatus->spindle_status[spindle_num].net_scale = scale;
    }

    /* read and process per-joint inputs */
    for (joint_num = 0; joint_num < ALL_JOINTS ; joint_num++) {
	/* point to joint HAL data */
	joint_data = &(emcmot_hal_data->joint[joint_num]);
	/* point to joint data */
	joint = &joints[joint_num];
	if (!GET_JOINT_ACTIVE_FLAG(joint)) {
	    /* if joint is not active, skip it */
	    continue;
	}
	/* copy data from HAL to joint structure */
	joint->motor_pos_fb = hal_get_real(joint_data->motor_pos_fb);
	/* calculate pos_fb */
	if (( get_homing_at_index_search_wait(joint_num) ) &&
	    ( get_index_enable(joint_num) == 0 )) {
	    /* special case - we're homing the joint, and it just
	       hit the index.  The encoder count might have made a
	       step change.  The homing code will correct for it
	       later, so we ignore motor_pos_fb and set pos_fb
	       to match the commanded value instead. */
	    joint->pos_fb = joint->pos_cmd;
	} else {
	    /* normal case: subtract backlash comp and motor offset */
	    joint->pos_fb = joint->motor_pos_fb -
		(joint->backlash_filt + joint->motor_offset);
	}
	/* calculate following error */
	if ( IS_EXTRA_JOINT(joint_num) && get_homed(joint_num) ) {
	    joint->ferror = 0; // not relevant for homed extrajoints
	} else {
	    joint->ferror = joint->pos_cmd - joint->pos_fb;
	}
	abs_ferror = fabs(joint->ferror);
	/* update maximum ferror if needed */
	if (abs_ferror > joint->ferror_high_mark) {
	    joint->ferror_high_mark = abs_ferror;
	}

	/* calculate following error limit */
	if (joint->vel_limit > 0.0) {
	    joint->ferror_limit =
		joint->max_ferror * fabs(joint->vel_cmd) / joint->vel_limit;
	} else {
	    joint->ferror_limit = 0;
	}
	if (joint->ferror_limit < joint->min_ferror) {
	    joint->ferror_limit = joint->min_ferror;
	}
	/* update following error flag */
	if (abs_ferror > joint->ferror_limit) {
	    SET_JOINT_FERROR_FLAG(joint, 1);
	} else {
	    SET_JOINT_FERROR_FLAG(joint, 0);
	}

	/* read limit switches */
	if (hal_get_bool(joint_data->pos_lim_sw)) {
	    SET_JOINT_PHL_FLAG(joint, 1);
	} else {
	    SET_JOINT_PHL_FLAG(joint, 0);
	}
	if (hal_get_bool(joint_data->neg_lim_sw)) {
	    SET_JOINT_NHL_FLAG(joint, 1);
	} else {
	    SET_JOINT_NHL_FLAG(joint, 0);
	}
	joint->on_pos_limit = GET_JOINT_PHL_FLAG(joint);
	joint->on_neg_limit = GET_JOINT_NHL_FLAG(joint);
	/* read amp fault input */
	if (hal_get_bool(joint_data->amp_fault)) {
	    SET_JOINT_FAULT_FLAG(joint, 1);
	} else {
	    SET_JOINT_FAULT_FLAG(joint, 0);
	}
    }

    // a fault was signalled during a spindle-orient in progress
    // signal error, and cancel the orient
    for (spindle_num = 0; spindle_num < emcmotConfig->numSpindles; spindle_num++){
        if(hal_get_bool(emcmot_hal_data->spindle[spindle_num].spindle_amp_fault)){
            emcmotStatus->spindle_status[spindle_num].fault = 1;
        }else{
            emcmotStatus->spindle_status[spindle_num].fault = 0;
        }
		if (hal_get_bool(emcmot_hal_data->spindle[spindle_num].spindle_orient)) {
			if (hal_get_sint(emcmot_hal_data->spindle[spindle_num].spindle_orient_fault)) {
				emcmotStatus->spindle_status[spindle_num].orient_state = EMCMOT_ORIENT_FAULTED;
				hal_set_bool(emcmot_hal_data->spindle[spindle_num].spindle_orient, 0);
				emcmotStatus->spindle_status[spindle_num].orient_fault =
						hal_get_sint(emcmot_hal_data->spindle[spindle_num].spindle_orient_fault);
				reportError(_("fault %ld during orient in progress"),
						emcmotStatus->spindle_status[spindle_num].orient_fault);
				emcmotStatus->commandStatus = EMCMOT_COMMAND_INVALID_COMMAND;
				tpAbort(&emcmotInternal->coord_tp);
				SET_MOTION_ERROR_FLAG(1);
			} else if (hal_get_bool(emcmot_hal_data->spindle[spindle_num].spindle_is_oriented)) {
				hal_set_bool(emcmot_hal_data->spindle[spindle_num].spindle_orient, 0);
				hal_set_bool(emcmot_hal_data->spindle[spindle_num].spindle_locked, 1);
				emcmotStatus->spindle_status[spindle_num].locked = 1;
				emcmotStatus->spindle_status[spindle_num].brake = 1;
				emcmotStatus->spindle_status[spindle_num].orient_state = EMCMOT_ORIENT_COMPLETE;
				rtapi_print_msg(RTAPI_MSG_DBG, "SPINDLE_ORIENT complete, spindle locked");
			}
		}
    }
    // if jog in progress stop the jog if requested
    if (enables & hal_get_bool(emcmot_hal_data->jog_is_active) && (hal_get_bool(emcmot_hal_data->jog_stop) || hal_get_bool(emcmot_hal_data->jog_stop_immediate))) {
        joint_jog_abort_all(hal_get_bool(emcmot_hal_data->jog_stop_immediate));
        axis_jog_abort_all(hal_get_bool(emcmot_hal_data->jog_stop_immediate));
        if (hal_get_bool(emcmot_hal_data->jog_stop_immediate)) {
          reportError("Jog aborted by jog-stop-immediate");
        } else {
          reportError("Jog aborted by jog-stop");
        }
    }
}

static void joint_jog_abort_all(bool immediate)
{
    int jNum;
    emcmot_joint_t *joint;
    for (jNum = 0; jNum < NO_OF_KINS_JOINTS; jNum++) {
        joint = &joints[jNum];
        joint->free_tp.enable = 0;
        joint->kb_jjog_active = 0;
        joint->wheel_jjog_active = 0;
        if (immediate) {
          joint->free_tp.curr_vel = 0.0;
        }
    }
}

static void do_forward_kins(void)
{
/* there are four possibilities for kinType:

   IDENTITY: Both forward and inverse kins are available, and they
   can used without an initial guess, even if one or more joints
   are not homed.  In this case, we apply the forward kins to the
   joint->pos_fb to produce carte_pos_fb, and if all axes are homed
   we set carte_pos_fb_ok to 1 to indicate that the feedback data
   is good.

   BOTH: Both forward and inverse kins are available, but the forward
   kins need an initial guess, and/or the kins require all joints to
   be homed before they work properly.  Here we must tread carefully.
   IF all the joints have been homed, we apply the forward kins to
   the joint->pos_fb to produce carte_pos_fb, and set carte_pos_fb_ok
   to indicate that the feedback is good.  We use the previous value
   of carte_pos_fb as the initial guess.  If all joints have not been
   homed, we don't call the kinematics, instead we set carte_pos_fb to
   the cartesean coordinates of home, as stored in the global worldHome,
   and we set carte_fb_ok to 0 to indicate that the feedback is invalid.
\todo  FIXME - maybe setting to home isn't the right thing to do.  We need
   it to be set to home eventually, (right before the first attempt to
   run the kins), but that doesn't mean we should say we're at home
   when we're not.

   INVERSE_ONLY: Only inverse kinematics are available, forward
   kinematics cannot be used.  So we have to fake it, the question is
   simply "what way of faking it is best".  In free mode, or if all
   axes have not been homed, the feedback position is unknown.  If
   we are in teleop or coord mode, or if we are in free mode and all
   axes are homed, and haven't been moved since they were homed, then
   we set carte_pos_fb to carte_pos_cmd, and set carte_pos_fb_ok to 1.
   If we are in free mode, and any joint is not homed, or any joint has
   moved since it was homed, we leave cart_pos_fb alone, and set
   carte_pos_fb_ok to 0.

   FORWARD_ONLY: Only forward kinematics are available, inverse kins
   cannot be used.  This exists for completeness only, since EMC won't
   work without inverse kinematics.

*/

/*! \todo FIXME FIXME FIXME - need to put a rate divider in here, run it
   at the traj rate */

    double joint_pos[EMCMOT_MAX_JOINTS] = {0,};
    int joint_num, result;
    emcmot_joint_t *joint;
    /* the forward has solved since all joints were last homed */
    static bool fb_solved = 0;
    EmcPose seed;

    /* copy joint position feedback to local array */
    for (joint_num = 0; joint_num < NO_OF_KINS_JOINTS; joint_num++) {
	/* point to joint struct */
	joint = &joints[joint_num];
	/* copy feedback */
	joint_pos[joint_num] = joint->pos_fb;
    }
    switch (emcmotConfig->kinType) {

    case KINEMATICS_IDENTITY:
	kinematicsForward(joint_pos, &emcmotStatus->carte_pos_fb, &fflags,
	    &iflags);
	if (get_allhomed()) {
	    emcmotStatus->carte_pos_fb_ok = 1;
	} else {
	    emcmotStatus->carte_pos_fb_ok = 0;
	}
	break;

    case KINEMATICS_BOTH:
        if (get_allhomed()) {
            /* home is the initial guess only until the forward has solved
               once: after a failure, home can be far from the joints, and
               an iterative forward started there fails again or converges
               to another pose with the same joints, and then stays on it */
            if (!emcmotStatus->carte_pos_fb_ok && !fb_solved) {
                emcmotStatus->carte_pos_fb = emcmotStatus->world_home;
            }
            seed = emcmotStatus->carte_pos_fb;
            /* calculate Cartesean position feedback from joint pos fb */
            result =
                kinematicsForward(joint_pos, &emcmotStatus->carte_pos_fb,
                &fflags, &iflags);
            /* check to make sure kinematics converged */
            if (result < 0) {
                /* error during kinematics calculations; keep the last
                   pose as the next guess */
                emcmotStatus->carte_pos_fb = seed;
                emcmotStatus->carte_pos_fb_ok = 0;
            } else {
                /* it worked! */
                emcmotStatus->carte_pos_fb_ok = 1;
                fb_solved = 1;
            }
        } else {
            emcmotStatus->carte_pos_fb_ok = 0;
            fb_solved = 0;
        }
	break;

    case KINEMATICS_INVERSE_ONLY:

	if ((GET_MOTION_COORD_FLAG()) || (GET_MOTION_TELEOP_FLAG())) {
	    /* use Cartesean position command as feedback value */
	    emcmotStatus->carte_pos_fb = emcmotStatus->carte_pos_cmd;
	    emcmotStatus->carte_pos_fb_ok = 1;
	} else {
	    emcmotStatus->carte_pos_fb_ok = 0;
	}
	break;

    default:
	emcmotStatus->carte_pos_fb_ok = 0;
	break;
    }
}

static void process_probe_inputs(void)
{
    static int old_probeVal = 0;
    unsigned char probe_type = emcmotStatus->probe_type;

    // don't error
    char probe_suppress = probe_type & 1;

    // trigger when the probe clears, instead of the usual case of triggering when it trips
    char probe_whenclears = !!(probe_type & 2);

    /* read probe input */
    emcmotStatus->probeVal = hal_get_bool(emcmot_hal_data->probe_input);
    if (emcmotStatus->probing) {
        /* check if the probe has been tripped */
        if (emcmotStatus->probeVal ^ probe_whenclears) {
            /* remember the current position */
            emcmotStatus->probedPos = emcmotStatus->carte_pos_fb;
            /* stop! */
            emcmotStatus->probing = 0;
            emcmotStatus->probeTripped = 1;
            tpAbort(&emcmotInternal->coord_tp);
        /* check if the probe hasn't tripped, but the move finished */
        } else if (GET_MOTION_INPOS_FLAG() && tpQueueDepth(&emcmotInternal->coord_tp) == 0) {
            /* we are already stopped, but we need to remember the current
               position here, because it will still be queried */
            emcmotStatus->probedPos = emcmotStatus->carte_pos_fb;
            emcmotStatus->probing = 0;
            if (probe_suppress) {
                emcmotStatus->probeTripped = 0;
            } else if(probe_whenclears) {
                reportError(_("G38.4 move finished without breaking contact."));
                SET_MOTION_ERROR_FLAG(1);
            } else {
                reportError(_("G38.2 move finished without making contact."));
                SET_MOTION_ERROR_FLAG(1);
            }
        }
    } else if (!old_probeVal && emcmotStatus->probeVal) {
        // not probing, but we have a rising edge on the probe.
        // this could be expensive if we don't stop.

        if(!GET_MOTION_INPOS_FLAG() && tpQueueDepth(&emcmotInternal->coord_tp)) {
            // running an command
            if (emcmotStatus->motionType != EMC_MOTION_TYPE_PROBING) {
                tpAbort(&emcmotInternal->coord_tp);
                reportError(_("Probe tripped during non-probe move."));
                SET_MOTION_ERROR_FLAG(1);
            }
        } else {
            // not running a command
            int i;
            int aborted = 0;

            for(i=0; i<NO_OF_KINS_JOINTS; i++) {
                emcmot_joint_t *joint = &joints[i];

                if (!GET_JOINT_ACTIVE_FLAG(joint)) {
                    /* if joint is not active, skip it */
                    continue;
                }

                // inhibit_probe_home_error is set by [TRAJ]->NO_PROBE_HOME_ERROR in the ini file
                if (!emcmotConfig->inhibit_probe_home_error) {
                    // abort any homing
                    if(get_homing(i)) {
                        do_cancel_homing(i);
                        aborted=1;
                    }
                }

                // inhibit_probe_jog_error is set by [TRAJ]->NO_PROBE_JOG_ERROR in the ini file
                if (!emcmotConfig->inhibit_probe_jog_error) {
                    // abort any joint jogs
                    if(joint->free_tp.enable == 1) {
                        joint->free_tp.enable = 0;
                        // since homing uses free_tp, this protection of aborted
                        // is needed so the user gets the correct error.
                        if(!aborted) aborted=2;
                    }
                }
            }
            if (!emcmotConfig->inhibit_probe_jog_error) {
                if (axis_jog_abort_all(1)) {
                    aborted = 3;
                }
            }

            if(aborted == 1) {
                reportError(_("Probe tripped during homing motion."));
            }

            if(aborted == 2) {
                reportError(_("Probe tripped during a joint jog."));
            }
            if(aborted == 3) {
                reportError(_("Probe tripped during a coordinate jog."));
            }
        }
    }
    old_probeVal = emcmotStatus->probeVal;
}

static void check_for_faults(void)
{
    int joint_num, spindle_num, error_num;
    emcmot_joint_t *joint;
    int neg_limit_override, pos_limit_override;

    /* check for various global fault conditions */
    /* only check enable input if running */
    if ( GET_MOTION_ENABLE_FLAG() != 0 ) {
	if ( !hal_get_bool(emcmot_hal_data->enable) ) {
	    reportError(_("motion stopped by enable input"));
	    emcmotInternal->enabling = 0;
	}
    }
    /* check for spindle ampfifier errors */
    for (spindle_num = 0; spindle_num < emcmotConfig->numSpindles; spindle_num++){
        if(emcmotStatus->spindle_status[spindle_num].fault && GET_MOTION_ENABLE_FLAG()){
            reportError(_("spindle %d amplifier fault"), spindle_num);
            emcmotInternal->enabling = 0;
        }
    }
    /* check for various joint fault conditions */
    for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
	/* point to joint data */
	joint = &joints[joint_num];
	/* only check active, enabled axes */
	if ( GET_JOINT_ACTIVE_FLAG(joint) && GET_JOINT_ENABLE_FLAG(joint) ) {
	    /* are any limits for this joint overridden? */
	    neg_limit_override = emcmotStatus->overrideLimitMask & ( 1 << (joint_num*2));
	    pos_limit_override = emcmotStatus->overrideLimitMask & ( 2 << (joint_num*2));
	    /* check for hard limits */
	    if ((GET_JOINT_PHL_FLAG(joint) && ! pos_limit_override ) ||
		(GET_JOINT_NHL_FLAG(joint) && ! neg_limit_override )) {
		/* joint is on limit switch, should we trip?  Not while it
		   homes, nor while another joint homes if its limit input is
		   a shared home switch and it stands still: then only that
		   switch can be pressed. */
		if (get_homing(joint_num)
		    || (joint->home_shared_limits
		        && get_homing_is_active()
		        && emcmotStatus->motion_state == EMCMOT_MOTION_FREE
		        && !joint->free_tp.active)) {
		    /* no, ignore limits */
		} else {
		    /* trip on limits */
		    if (!GET_JOINT_ERROR_FLAG(joint)) {
			/* report the error just this once */
			reportError(_("joint %d on limit switch error"),
			    joint_num);
		    }
		    SET_JOINT_ERROR_FLAG(joint, 1);
		    emcmotInternal->enabling = 0;
		}
	    }
	    /* check for amp fault */
	    if (GET_JOINT_FAULT_FLAG(joint)) {
		/* joint is faulted, trip */
		if (!GET_JOINT_ERROR_FLAG(joint)) {
		    /* report the error just this once */
		    reportError(_("joint %d amplifier fault"), joint_num);
		}
		SET_JOINT_ERROR_FLAG(joint, 1);
		emcmotInternal->enabling = 0;
	    }
	    /* check for excessive following error */
	    if (GET_JOINT_FERROR_FLAG(joint)) {
		if (!GET_JOINT_ERROR_FLAG(joint)) {
		    /* report the error just this once */
		    reportError(_("joint %d following error"), joint_num);
		}
		SET_JOINT_ERROR_FLAG(joint, 1);
		emcmotInternal->enabling = 0;
	    }
	/* end of if JOINT_ACTIVE_FLAG(joint) */
	}
    /* end of check for joint faults loop */
    }

    /* Check Miscellaneous faults */
    for (error_num=0; error_num < emcmotConfig->numMiscError; error_num++){
      if(emcmotStatus->misc_error[error_num] && GET_MOTION_ENABLE_FLAG()) {
        reportError(_("Motion Stopped by misc error %d"), error_num);
        emcmotInternal->enabling = 0;
      }
    }
}

/* The joints a joint interpolated segment ended on, held while the
   planner stays at that point: a module's inverse answers with its own
   joint set, which a robot wrist reaches with the forearm turned half a
   revolution from the one asked for.  The hold ends when the point moves. */
static int joint_hold_valid = 0;
static double joint_hold[EMCMOT_MAX_JOINTS];
static EmcPose joint_hold_pose;

/* whether two machine points are within tol of each other on every axis */
static int carte_pos_within(const EmcPose *a, const EmcPose *b, double tol)
{
    return fabs(a->tran.x - b->tran.x) < tol && fabs(a->tran.y - b->tran.y) < tol
	&& fabs(a->tran.z - b->tran.z) < tol
	&& fabs(a->a - b->a) < tol && fabs(a->b - b->b) < tol && fabs(a->c - b->c) < tol
	&& fabs(a->u - b->u) < tol && fabs(a->v - b->v) < tol && fabs(a->w - b->w) < tol;
}

/* whether two machine points are the same, to a hair either way */
static int same_carte_pos(const EmcPose *a, const EmcPose *b)
{
    return carte_pos_within(a, b, 1e-9);
}

/* A tool offset the module applies has changed under the point.  The
   machine stays where it is: the point is re-read from the joints under
   the new offset, and the joints are held there, since the inverse of the
   re-read point may answer with another joint set.  The interpreter
   works out the same point ahead of motion and sends it along when it
   can evaluate the kinematics; where the two disagree, or where it could
   not say and the point moved, the program is not let go on from a point
   the interpreter does not have.  Nothing to do outside coordinated mode:
   the point follows the joints there anyway. */
void emcmotToolOffsetChanged(const EmcPose *from, const EmcPose *to,
                             const EmcPose *expected, int have_expected)
{
    const double tol = 1e-4;
    double joint_pos[EMCMOT_MAX_JOINTS] = {0,};
    EmcPose was = emcmotStatus->carte_pos_cmd;
    EmcPose now;
    int joint_num;

    if (same_carte_pos(from, to) || !GET_MOTION_COORD_FLAG()) { return; }
    for (joint_num = 0; joint_num < emcmotConfig->numJoints; joint_num++) {
        joint_pos[joint_num] = joints[joint_num].coarse_pos;
    }
    if (reanchor_pose(joint_pos, &now) != 0) {
        reportError(_("the kinematics cannot place the tool from the joints"
                      " after the tool offset change"));
        SET_MOTION_ERROR_FLAG(1);
        return;
    }
    for (joint_num = 0; joint_num < EMCMOT_MAX_JOINTS; joint_num++) {
        joint_hold[joint_num] = joint_pos[joint_num];
    }
    joint_hold_pose = now;
    joint_hold_valid = 1;

    if (have_expected) {
        if (!carte_pos_within(&emcmotStatus->carte_pos_cmd, expected, tol)) {
            reportError(_("the tool offset change put the point at"
                          " %.4f %.4f %.4f, the interpreter expected"
                          " %.4f %.4f %.4f"),
                        emcmotStatus->carte_pos_cmd.tran.x,
                        emcmotStatus->carte_pos_cmd.tran.y,
                        emcmotStatus->carte_pos_cmd.tran.z,
                        expected->tran.x, expected->tran.y, expected->tran.z);
            SET_MOTION_ERROR_FLAG(1);
        }
    } else if (!carte_pos_within(&was, &now, tol)) {
        reportError(_("the tool offset change moved the point under a"
                      " kinematics the interpreter cannot evaluate;"
                      " change the tool offset with the machine untilted"));
        SET_MOTION_ERROR_FLAG(1);
    }
}

static void set_operating_mode(void)
{
    int joint_num;
    emcmot_joint_t *joint;
    double positions[EMCMOT_MAX_JOINTS];

    /* check for disabling */
    if (!emcmotInternal->enabling && GET_MOTION_ENABLE_FLAG()) {
	/* clear out the motion emcmotInternal->coord_tp and interpolators */
	tpClear(&emcmotInternal->coord_tp);
	for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
	    /* point to joint data */
	    joint = &joints[joint_num];
	    /* disable free mode planner */
	    joint->free_tp.enable = 0;
	    joint->free_tp.curr_vel = 0.0;
        joint->free_tp.curr_acc = 0.0;
	    /* drain coord mode interpolators */
	    cubicDrain(&(joint->cubic));
	    if (GET_JOINT_ACTIVE_FLAG(joint)) {
		SET_JOINT_INPOS_FLAG(joint, 1);
		SET_JOINT_ENABLE_FLAG(joint, 0);
		do_cancel_homing(joint_num);
	    }
	    /* don't clear the joint error flag, since that may signify why
	       we just went into disabled state */
	}

    axis_jog_abort_all(1);

	SET_MOTION_ENABLE_FLAG(0);
	/* don't clear the motion error flag, since that may signify why we
	   just went into disabled state */
    }

    /* check for emcmotInternal->enabling */
    if (emcmotInternal->enabling && !GET_MOTION_ENABLE_FLAG()) {
        if (hal_get_bool(emcmot_hal_data->eoffset_limited)) {
            reportError("Note: Motion enabled after reaching a coordinate "
                        "soft limit with active external offsets");
            hal_set_bool(emcmot_hal_data->eoffset_limited, 0);
        }
        axis_initialize_external_offsets();
        tpSetPos(&emcmotInternal->coord_tp, &emcmotStatus->carte_pos_cmd);
	for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
	    /* point to joint data */
	    joint = &joints[joint_num];
	    joint->free_tp.curr_pos = joint->pos_cmd;
	    if (GET_JOINT_ACTIVE_FLAG(joint)) {
		SET_JOINT_ENABLE_FLAG(joint, 1);
		do_cancel_homing(joint_num);
	    }
	    /* clear any outstanding joint errors when going into enabled
	       state */
	    SET_JOINT_ERROR_FLAG(joint, 0);
	}
	if ( !GET_MOTION_ENABLE_FLAG() ) {
            if (GET_MOTION_TELEOP_FLAG()) {
                axis_sync_teleop_tp_to_carte_pos(0, pcmd_p);
            }
	}
	SET_MOTION_ENABLE_FLAG(1);
	/* clear any outstanding motion errors when going into enabled state */
	SET_MOTION_ERROR_FLAG(0);
    }

    /* check for entering teleop mode */
    if (emcmotInternal->teleoperating && !GET_MOTION_TELEOP_FLAG()) {
	if (GET_MOTION_INPOS_FLAG()) {

	    /* update coordinated emcmotInternal->coord_tp position */
	    tpSetPos(&emcmotInternal->coord_tp, &emcmotStatus->carte_pos_cmd);
	    /* drain the cubics so they'll synch up */
	    for (joint_num = 0; joint_num < EMCMOT_MAX_JOINTS; joint_num++) {
		if (joint_num < NO_OF_KINS_JOINTS) {
		/* point to joint data */
		    joint = &joints[joint_num];
		    if (coord_cubic_active && hal_get_bool(emcmot_hal_data->eoffset_active)) {
		        //skip
		    } else {
		        cubicDrain(&(joint->cubic));
		    }
		    positions[joint_num] = joint->coarse_pos;
		} else {
		    positions[joint_num] = 0;
		}
	    }
	    coord_cubic_active = 0;
	    /* Initialize things to do when starting teleop mode. */
	    SET_MOTION_TELEOP_FLAG(1);
	    SET_MOTION_COORD_FLAG(0);
	    SET_MOTION_ERROR_FLAG(0);

            kinematicsForward(positions, &emcmotStatus->carte_pos_cmd, &fflags, &iflags);
            // entering teleop (INPOS), remove ext offsets
            axis_sync_teleop_tp_to_carte_pos(-1, pcmd_p);
	} else {
	    /* not in position-- defer the mode change; the request stays
	       pending and is honored when motion comes to rest */
	}
    } else {
	if (GET_MOTION_INPOS_FLAG()) {
	    if (!emcmotInternal->teleoperating && GET_MOTION_TELEOP_FLAG()) {
		SET_MOTION_TELEOP_FLAG(0);
		if (!emcmotInternal->coordinating) {
		    for (joint_num = 0; joint_num < NO_OF_KINS_JOINTS; joint_num++) {
			/* point to joint data */
			joint = &joints[joint_num];
			/* update free planner positions */
			joint->free_tp.curr_pos = joint->pos_cmd;
		    }
		}
	    }
	}

	/* check for entering coordinated mode */
	if (emcmotInternal->coordinating && !GET_MOTION_COORD_FLAG()) {
	    if (GET_MOTION_INPOS_FLAG()) {
		/* preset traj planner to current position */

                // subtract at coord mode start
                axis_apply_ext_offsets_to_carte_pos(-1, pcmd_p);

		tpSetPos(&emcmotInternal->coord_tp, &emcmotStatus->carte_pos_cmd);
		/* drain the cubics so they'll synch up */
		for (joint_num = 0; joint_num < NO_OF_KINS_JOINTS; joint_num++) {
		    /* point to joint data */
		    joint = &joints[joint_num];
		    cubicDrain(&(joint->cubic));
		}
		/* clear the override limits flags */
		emcmotInternal->overriding = 0;
		emcmotStatus->overrideLimitMask = 0;
		SET_MOTION_COORD_FLAG(1);
		SET_MOTION_TELEOP_FLAG(0);
		SET_MOTION_ERROR_FLAG(0);
	    } else {
		/* not in position-- defer the mode change; the request stays
		   pending and is honored when motion comes to rest */
	    }
	}

	/* check entering free space mode */
	if (!emcmotInternal->coordinating && GET_MOTION_COORD_FLAG()) {
	    /* in position is the planner's; the joints follow it through
	       the cubics and come to rest a few cycles later. Taking
	       pos_cmd before that leaves them short of the end. A moving
	       external offset never rests, so it does not hold this up. */
	    int at_rest = 1;
	    for (joint_num = 0; joint_num < NO_OF_KINS_JOINTS; joint_num++) {
		CUBIC_STRUCT *cu = &joints[joint_num].cubic;
		if (cu->x0 != cu->x3 || cu->x1 != cu->x3 || cu->x2 != cu->x3) {
		    at_rest = 0;
		}
	    }
	    if (GET_MOTION_INPOS_FLAG()
		&& (at_rest || hal_get_bool(emcmot_hal_data->eoffset_active))) {
		for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
		    /* point to joint data */
		    joint = &joints[joint_num];
		    /* set joint planner curr_pos to current location */
		    joint->free_tp.curr_pos = joint->pos_cmd;
		    /* but it can stay disabled until a move is required */
		    joint->free_tp.enable = 0;
		}
		SET_MOTION_COORD_FLAG(0);
		SET_MOTION_TELEOP_FLAG(0);
		SET_MOTION_ERROR_FLAG(0);
	    } else {
		/* not in position-- defer the mode change; the request stays
		   pending and is honored when motion comes to rest */
	    }
	}
    }
    /*! \todo FIXME - this code is temporary - eventually this function will be
       cleaned up and simplified, and 'motion_state' will become the master
       for this info, instead of having to gather it from several flags */
    if (!GET_MOTION_ENABLE_FLAG()) {
	emcmotStatus->motion_state = EMCMOT_MOTION_DISABLED;
    } else if (GET_MOTION_TELEOP_FLAG()) {
	emcmotStatus->motion_state = EMCMOT_MOTION_TELEOP;
    } else if (GET_MOTION_COORD_FLAG()) {
	emcmotStatus->motion_state = EMCMOT_MOTION_COORD;
    } else {
	emcmotStatus->motion_state = EMCMOT_MOTION_FREE;
    }
} //set_operating_mode

static void handle_jjogwheels(void)
{
    int joint_num;
    emcmot_joint_t *joint;
    joint_hal_t *joint_data;
    rtapi_sint new_jjog_counts, delta;
    double distance, pos, stop_dist;
    static int first_pass = 1;	/* used to set initial conditions */

    for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
        double jaccel_limit;
	/* point to joint data */
	joint_data = &(emcmot_hal_data->joint[joint_num]);
	joint = &joints[joint_num];
	if (!GET_JOINT_ACTIVE_FLAG(joint)) {
	    /* if joint is not active, skip it */
	    continue;
	}

        // disallow accel bogus fractions
        rtapi_real jjog_accel_fraction = hal_get_real(joint_data->jjog_accel_fraction);
        if (    (jjog_accel_fraction > 1)
             || (jjog_accel_fraction < 0) ) {
            jaccel_limit = joint->acc_limit;
        } else {
            jaccel_limit = jjog_accel_fraction * joint->acc_limit;
        }
	/* get counts from jogwheel */
	new_jjog_counts = hal_get_sint(joint_data->jjog_counts);
	delta = new_jjog_counts - joint->old_jjog_counts;
	/* save value for next time */
	joint->old_jjog_counts = new_jjog_counts;
	/* initialization complete */
	if ( first_pass ) {
	    continue;
	}
	/* did the wheel move? */
	if ( delta == 0 ) {
	    /* no, nothing to do */
	    continue;
	}
        if (GET_MOTION_TELEOP_FLAG()) {
            joint->free_tp.enable = 0;
            return;
        }
	/* must be in free mode and enabled */
	if (GET_MOTION_COORD_FLAG()) {
	    continue;
	}
	if (!GET_MOTION_ENABLE_FLAG()) {
	    continue;
	}
	/* the jogwheel input for this joint must be enabled */
	if ( !hal_get_bool(joint_data->jjog_enable) ) {
	    continue;
	}
	/* must not be homing */
	if (get_homing_is_active() ) {
	    continue;
	}
	/* must not be doing a keyboard jog */
	if (joint->kb_jjog_active) {
	    continue;
	}
	if (emcmotStatus->net_feed_scale < 0.0001 ) {
	    /* don't jog if feedhold is on or if feed override is zero */
	    break;
	}
        if (get_home_needs_unlock_first(joint_num) ) {
            reportError("Can't wheel jog locking joint_num=%d",joint_num);
            continue;
        }
        if (get_home_is_synchronized(joint_num)) {
            if (emcmotConfig->kinType == KINEMATICS_IDENTITY) {
                rtapi_print_msg(RTAPI_MSG_ERR,
                "Homing is REQUIRED to wheel jog requested coordinate\n"
                "because joint (%d) home_sequence is synchronized (%d)\n"
                ,joint_num,get_home_sequence(joint_num) );
            } else {
                rtapi_print_msg(RTAPI_MSG_ERR,
                "Cannot wheel jog joint %d because home_sequence synchronized (%d)\n"
                ,joint_num,get_home_sequence(joint_num) );
            }
            continue;
        }
	/* calculate distance to jog */
	distance = delta * hal_get_real(joint_data->jjog_scale);
	/* check for joint already on hard limit */
	if (distance > 0.0 && GET_JOINT_PHL_FLAG(joint)) {
	    continue;
	}
	if (distance < 0.0 && GET_JOINT_NHL_FLAG(joint)) {
	    continue;
	}
	/* calc target position for jog */
	pos = joint->free_tp.pos_cmd + distance;
	/* don't jog past limits */
	refresh_jog_limits(joint,joint_num);
	if (pos > joint->max_jog_limit) {
	    continue;
	}
	if (pos < joint->min_jog_limit) {
	    continue;
	}
	/* The default is to move exactly as far as the wheel commands,
	   even if that move takes much longer than the wheel movement
	   that commanded it.  Some folks prefer that the move stop as
	   soon as the wheel does, even if that means not moving the
	   commanded distance.  Velocity mode is for those folks.  If
	   the command is faster than the machine can track, excess
	   command is simply dropped. */
	if ( hal_get_bool(joint_data->jjog_vel_mode) ) {
            double v = joint->vel_limit * emcmotStatus->net_feed_scale;
	    /* compute stopping distance at max speed */
	    stop_dist = v * v / ( 2 * jaccel_limit);
	    /* if commanded position leads the actual position by more
	       than stopping distance, discard excess command */
	    if ( pos > joint->pos_cmd + stop_dist ) {
		pos = joint->pos_cmd + stop_dist;
	    } else if ( pos < joint->pos_cmd - stop_dist ) {
		pos = joint->pos_cmd - stop_dist;
	    }
	}
        /* set target position and use full velocity and accel */
        joint->free_tp.pos_cmd = pos;
        joint->free_tp.max_vel = joint->vel_limit;
        joint->free_tp.max_acc = jaccel_limit;
        joint->free_tp.max_jerk = joint->jerk_limit;
	/* lock out other jog sources */
	joint->wheel_jjog_active = 1;
        /* and let it go */
        joint->free_tp.enable = 1;
	SET_JOINT_ERROR_FLAG(joint, 0);
	/* clear joint homed flag(s) if we don't have forward kins.
	   Otherwise, a transition into coordinated mode will incorrectly
	   assume the homed position. Do all if they've all been moved
	   since homing, otherwise just do this one */
	clearHomes(joint_num);
    }

    // done with initialization, do the whole thing from now on
    first_pass = 0;
}

/* A world jog is planned per axis against the [AXIS_L] limits, which say
   nothing about the joints once the kinematics is not the identity: a jog
   of C under the tool centre point with the head laid over swings the
   carriage through a circle.  Each cycle, before the teleop planners run,
   the module's Jacobian at the joints the machine stands in says how fast
   every joint would move per unit of the jog the planners were asked for,
   and how that rate has changed since the last cycle (what a carriage on a
   circle feels as centripetal), and the planners are capped so that no
   joint is asked for more than its own limits: the velocity by the joint
   velocity limits, read a stopping distance ahead since the rate keeps
   growing while the planners slow down, and by the acceleration budget
   the changing rate takes at that velocity (at most half); the
   acceleration by what the budget leaves.  All active axes scale together
   so the jog keeps its direction.  Nothing is done on the identity, or on
   a module without a Jacobian. */
static void teleop_joint_cap(double period)
{
    static double jac_prev[EMCMOT_MAX_JOINTS][EMCMOT_MAX_AXIS];
    static int have_prev = 0;
    static double acc_scale_prev = 1.0;
    double jac[EMCMOT_MAX_JOINTS][EMCMOT_MAX_AXIS];
    double joint_pos[EMCMOT_MAX_JOINTS];
    double vreq[EMCMOT_MAX_AXIS], areq[EMCMOT_MAX_AXIS], now[EMCMOT_MAX_AXIS];
    double rhat[EMCMOT_MAX_AXIS], ahat[EMCMOT_MAX_AXIS];
    double rnorm = 0.0, anorm = 0.0, speed = 0.0, ahead, vcap = 1e99, acap = 1e99;
    double vel_scale, acc_scale, stop_acc;
    const double tiny = 1e-12;
    int flags, a, j, pinned = 0;

    if (!kinematicsJacobian) { have_prev = 0; return; }
    flags = emcmotStatus->switchkins_flags[emcmotStatus->switchkins_type];
    if (flags >= 0 ? (flags & KINSTYPE_IDENTITY) != 0
                   : emcmotConfig->kinType == KINEMATICS_IDENTITY) {
        have_prev = 0;
        return;
    }
    /* the jog in world coordinates, a frame jog turned in already */
    if (!axis_teleop_request(vreq, areq, now)) { have_prev = 0; return; }
    for (a = 0; a < EMCMOT_MAX_AXIS; a++) {
        rnorm += vreq[a] * vreq[a];
        anorm += areq[a] * areq[a];
        speed += now[a] * now[a];
    }
    rnorm = sqrt(rnorm);
    anorm = sqrt(anorm);
    speed = sqrt(speed);
    if (rnorm < tiny || anorm < tiny) { have_prev = 0; return; }
    for (j = 0; j < NO_OF_KINS_JOINTS; j++) { joint_pos[j] = joints[j].pos_cmd; }
    if (kinematicsJacobian(joint_pos, &emcmotStatus->carte_pos_cmd, jac, &iflags) != 0) {
        axis_teleop_cap(1.0, 1.0);
        have_prev = 0;
        return;
    }
    /* the direction the jog was asked in, and the one the planners
       accelerate in, each at its own limit */
    for (a = 0; a < EMCMOT_MAX_AXIS; a++) {
        rhat[a] = vreq[a] / rnorm;
        ahat[a] = areq[a] / anorm;
    }
    /* the path the planners need to stop from the speed they are at,
       at the acceleration they were left last cycle */
    ahead = speed * speed / (2.0 * anorm * acc_scale_prev);
    for (j = 0; j < NO_OF_KINS_JOINTS; j++) {
        double rate = 0.0, change = 0.0, cap;
        for (a = 0; a < EMCMOT_MAX_AXIS; a++) {
            rate += jac[j][a] * rhat[a];
            if (have_prev) { change += (jac[j][a] - jac_prev[j][a]) * rhat[a]; }
        }
        rate = fabs(rate);
        /* how the rate changes per unit of path, from the last cycle */
        change = (have_prev && speed > tiny) ? fabs(change) / (speed * period) : 0.0;
        if (rate > tiny) {
            cap = joints[j].vel_limit / (rate + change * ahead);
            if (cap < vcap) { vcap = cap; }
        }
        if (change > tiny) {
            cap = sqrt(joints[j].acc_limit / (2.0 * change));
            if (cap < vcap) { vcap = cap; }
        }
        joint_pos[j] = change;      /* kept for the acceleration pass */
    }
    for (j = 0; j < NO_OF_KINS_JOINTS; j++) {
        double arate = 0.0, cap;
        for (a = 0; a < EMCMOT_MAX_AXIS; a++) { arate += jac[j][a] * ahat[a]; }
        arate = fabs(arate);
        if (arate > tiny) {
            cap = (joints[j].acc_limit - joint_pos[j] * vcap * vcap) / arate;
            if (cap < acap) { acap = cap; }
        }
    }
    /* the soft limits: a joint heading for one must still be able to stop
       at it, at half the acceleration the planners are left, and gets no
       further than it in one cycle.  A jog that has come to rest against
       one ends there, as a jog of a slide ends at its axis limit, and a
       jog away from it is free.  The room is read from where the planners
       have taken the joint, not from the interpolated command that follows
       it a few cycles behind, and a ten-millionth of the joint's range
       short, for the curve of the path over the last step; within one
       more the jog is at rest there */
    stop_acc = 0.5 * (acap < anorm ? acap : anorm);
    for (j = 0; j < NO_OF_KINS_JOINTS; j++) {
        double rate = 0.0, room, margin, cap;
        if (!GET_JOINT_ACTIVE_FLAG(&joints[j]) || !get_homed(j)) { continue; }
        for (a = 0; a < EMCMOT_MAX_AXIS; a++) { rate += jac[j][a] * rhat[a]; }
        if (fabs(rate) < tiny) { continue; }
        room = rate > 0.0 ? joints[j].max_pos_limit - joints[j].coarse_pos
                          : joints[j].coarse_pos - joints[j].min_pos_limit;
        margin = 1e-7 * (joints[j].max_pos_limit - joints[j].min_pos_limit);
        room -= margin;
        if (room <= margin) {
            cap = 0.0;
        } else {
            cap = sqrt(2.0 * stop_acc * room / fabs(rate));
            if (room / (fabs(rate) * period) < cap) { cap = room / (fabs(rate) * period); }
        }
        if (cap < vcap) {
            vcap = cap;
            pinned = cap < tiny;
        }
    }
    vel_scale = vcap / rnorm;
    acc_scale = acap / anorm;
    if (vel_scale > 1.0) { vel_scale = 1.0; }
    if (acc_scale > 1.0) { acc_scale = 1.0; }
    if (acc_scale < 1e-6) { acc_scale = 1e-6; }
    axis_teleop_cap(vel_scale, acc_scale);
    if (pinned && speed < tiny) { axis_jog_abort_all(0); }
    for (j = 0; j < EMCMOT_MAX_JOINTS; j++) {
        for (a = 0; a < EMCMOT_MAX_AXIS; a++) { jac_prev[j][a] = jac[j][a]; }
    }
    have_prev = 1;
    acc_scale_prev = acc_scale;
} // teleop_joint_cap()

static void get_pos_cmds(long period)
{
    int joint_num, result;
    emcmot_joint_t *joint;
    double positions[EMCMOT_MAX_JOINTS];
    double vel_lim;
    /* the forward has solved since all joints were last homed */
    static bool cmd_solved = 0;
    EmcPose seed;

    /* used in teleop mode to compute the max accell requested */
    int onlimit = 0;
    int joint_limit[EMCMOT_MAX_JOINTS][2];

    /* copy joint position feedback to local array */
    for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
	/* point to joint struct */
	joint = &joints[joint_num];
	/* copy coarse command */
	positions[joint_num] = joint->coarse_pos;
    }
    /* if less than a full complement of joints, zero out the rest */
    while ( joint_num < EMCMOT_MAX_JOINTS ) {
        positions[joint_num++] = 0.0;
    }

    /* RUN MOTION CALCULATIONS: */

    /* run traj planner code depending on the state */
    switch ( emcmotStatus->motion_state) {
    case EMCMOT_MOTION_FREE:
	/* in free mode, each joint is planned independently */
	/* initial value for flag, if needed it will be cleared below */
	SET_MOTION_INPOS_FLAG(1);
	for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
	    /* point to joint struct */
	    joint = &joints[joint_num];
	    if (!GET_JOINT_ACTIVE_FLAG(joint)) {
	        /* if joint is not active, skip it */
	        continue;
            }
            // extra joint is not managed herein after homing:
            if (IS_EXTRA_JOINT(joint_num) && get_homed(joint_num)) continue;

	    if(joint->acc_limit > emcmotStatus->acc)
		joint->acc_limit = emcmotStatus->acc;
        if(joint->jerk_limit > emcmotStatus->jerk)
        joint->jerk_limit = emcmotStatus->jerk;
	    /* compute joint velocity limit */
            if (   (emcmotStatus->motion_state != EMCMOT_MOTION_FREE)
                && get_home_is_idle(joint_num) ) {
                /* velocity limit = joint limit * global scale factor */
                /* the global factor is used for feedrate override */
                vel_lim = joint->vel_limit * emcmotStatus->net_feed_scale;
                /* must not be greater than the joint physical limit */
                if (vel_lim > joint->vel_limit) {
                    vel_lim = joint->vel_limit;
                }
                /* set vel limit in free TP */
               if (vel_lim < joint->free_tp.max_vel)
                   joint->free_tp.max_vel = vel_lim;
            } else {
                /* except if homing, when we set free_tp max vel in do_homing */
            }
            /* set acc limit in free TP */
            /* execute free TP */
            if (joint->wheel_jjog_active) {
                double jaccel_limit;
                joint_hal_t *joint_data;
                joint_data = &(emcmot_hal_data->joint[joint_num]);
                rtapi_real jjog_accel_fraction = hal_get_real(joint_data->jjog_accel_fraction);
                if (    (jjog_accel_fraction > 1)
                     || (jjog_accel_fraction < 0) ) {
                     jaccel_limit = joint->acc_limit;
                } else {
                   jaccel_limit = jjog_accel_fraction * joint->acc_limit;
                }
                joint->free_tp.max_acc = jaccel_limit;
            } else {
                joint->free_tp.max_acc = joint->acc_limit;
            }
            joint->free_tp.max_jerk = joint->jerk_limit;
            simple_tp_update(&(joint->free_tp), servo_period );
            /* copy free TP output to pos_cmd and coarse_pos */
            joint->jerk_cmd = joint->free_tp.curr_jerk;
            joint->pos_cmd = joint->free_tp.curr_pos;
            joint->vel_cmd = joint->free_tp.curr_vel;
            //no acceleration output form simple_tp, but the pin will
            //still show the acceleration from the interpolation.
            //it's delayed, but that's ok during jogging or homing.
            joint->acc_cmd = 0.0;
            joint->coarse_pos = joint->free_tp.curr_pos;
            /* update joint status flag and overall status flag */
            if ( joint->free_tp.active ) {
		/* active TP means we're moving, so not in position */
		SET_JOINT_INPOS_FLAG(joint, 0);
		SET_MOTION_INPOS_FLAG(0);
		/* is any limit disabled for this move? */
		if ( emcmotStatus->overrideLimitMask ) {
                    emcmotInternal->overriding = 1;
		}
            } else {
		SET_JOINT_INPOS_FLAG(joint, 1);
		/* joint has stopped, so any outstanding jogs are done */
		joint->kb_jjog_active = 0;
		joint->wheel_jjog_active = 0;
            }
	}//for loop for joints
	/* if overriding is true and we're in position, the jog
	   is complete, and the limits should be re-enabled */
	if ( (emcmotInternal->overriding ) && ( GET_MOTION_INPOS_FLAG() ) ) {
	    emcmotStatus->overrideLimitMask = 0;
	    emcmotInternal->overriding = 0;
	}
	/*! \todo FIXME - this should run at the traj rate */
	switch (emcmotConfig->kinType) {

	case KINEMATICS_IDENTITY:
	    kinematicsForward(positions, &emcmotStatus->carte_pos_cmd, &fflags, &iflags);
	    if (get_allhomed()) {
		emcmotStatus->carte_pos_cmd_ok = 1;
	    } else {
		emcmotStatus->carte_pos_cmd_ok = 0;
	    }
	    break;

	case KINEMATICS_BOTH:
            if (get_allhomed()) {
                /* home is the initial guess only until the forward has
                   solved once, as for the feedback */
                if (!emcmotStatus->carte_pos_cmd_ok && !cmd_solved) {
                    emcmotStatus->carte_pos_cmd = emcmotStatus->world_home;
                }
                seed = emcmotStatus->carte_pos_cmd;
                /* calculate Cartesean position command from joint coarse pos cmd */
                result =
                    kinematicsForward(positions, &emcmotStatus->carte_pos_cmd, &fflags, &iflags);
                /* check to make sure kinematics converged */
                if (result < 0) {
                    /* error during kinematics calculations; keep the last
                       pose as the next guess */
                    emcmotStatus->carte_pos_cmd = seed;
                    emcmotStatus->carte_pos_cmd_ok = 0;
                } else {
                    /* it worked! */
                    emcmotStatus->carte_pos_cmd_ok = 1;
                    cmd_solved = 1;
                }
            } else {
                emcmotStatus->carte_pos_cmd_ok = 0;
                cmd_solved = 0;
            }
	    break;

	case KINEMATICS_INVERSE_ONLY:
	    emcmotStatus->carte_pos_cmd_ok = 0;
	    break;

	default:
	    emcmotStatus->carte_pos_cmd_ok = 0;
	    break;
	}
        /* end of FREE mode */
	break;

    case EMCMOT_MOTION_COORD:
        axis_jog_abort_all(1);

	/* check joint 0 to see if the interpolators are empty */
	coord_cubic_active = 1;
	while (cubicNeedNextPoint(&(joints[0].cubic))) {
	    /* they're empty, pull next point(s) off Cartesian planner */
	    /* run coordinated trajectory planning cycle */

	    emcmotJointLineResync();
	    tpRunCycle(&emcmotInternal->coord_tp, period);

            if (emcmotStatus->syncOverrunSpindle) {
                tpAbort(&emcmotInternal->coord_tp);
                reportError(_("spindle-synchronized move exceeds axis limits: "
                              "spindle %d is outrunning the axis by %f per "
                              "second, reduce the spindle speed or the pitch"),
                            emcmotStatus->syncOverrunSpindle - 1,
                            emcmotStatus->syncOverrunError);
                emcmotStatus->syncOverrunSpindle = 0;
                SET_MOTION_ERROR_FLAG(1);
            }

	    if (tpGetJointPos(&emcmotInternal->coord_tp, positions) > 0) {
		/* a joint interpolated segment: the planner hands out the
		   joints and the forward kinematics says where the tool is,
		   for status and for the display; nothing is inverted, and
		   the planner's own position is the chord between the ends.
		   The joints are commanded either way; a forward that fails,
		   as an iterating one can at a singularity, leaves the last
		   solved position reported rather than an unsolved one.
		   On a line on another kinematics type the joints between
		   the ends are that type's inverse of the line's pose, seeded
		   from the last cycle's and kept on the segment, as the type
		   in force would solve its own line */
		EmcPose pose = emcmotStatus->carte_pos_cmd;
		int path = tpGetJointPath(&emcmotInternal->coord_tp, &pose);
		result = 0;
		if (path >= 0) {
		    result = kinematicsInverseOf
			? kinematicsInverseOf(path, &pose, positions, &iflags, &fflags) : -1;
		    if (result == 0) {
			tpSetJointPos(&emcmotInternal->coord_tp, positions);
		    }
		    pose = emcmotStatus->carte_pos_cmd;
		}
		if (result != 0) {
		    /* reported below */
		} else if (kinematicsForward(positions, &pose, &fflags, &iflags) == 0) {
		    emcmotStatus->carte_pos_cmd = pose;
		    emcmotStatus->carte_pos_cmd_ok = 1;
		} else {
		    emcmotStatus->carte_pos_cmd_ok = 0;
		}
	    } else {
	    /* a joint interpolated segment that ended this cycle is gone
	       from the queue: its end joints seed the inverse, since the
	       modules that read their rotary angles from the seed would
	       otherwise get last cycle's */
	    int joint_end_fresh = tpTakeJointEnd(&emcmotInternal->coord_tp, positions);
            /* get new commanded traj pos */
            tpGetPos(&emcmotInternal->coord_tp, &emcmotStatus->carte_pos_cmd);

	    /* a line steered through a pole: its joints go straight, the
	       tool points where they put it and the tip stays on the line,
	       so the direction is read from the forward of those joints and
	       the inverse below solves the rest for the tip */
	    {
		int steer_joint[EMCMOT_STEER_JOINTS];
		double steer_at[EMCMOT_STEER_JOINTS];
		int n = tpGetSteer(&emcmotInternal->coord_tp, steer_joint, steer_at);
		if (n > 0) {
		    EmcPose dir = emcmotStatus->carte_pos_cmd;
		    int i;
		    for (i = 0; i < n; i++) { positions[steer_joint[i]] = steer_at[i]; }
		    if (kinematicsForward(positions, &dir, &fflags, &iflags) != 0) {
			reportError(_("the kinematics cannot point the tool from the joints"
				      " of a move steered through a pole"));
			SET_MOTION_ERROR_FLAG(1);
			emcmotInternal->enabling = 0;
			break;
		    }
		    emcmotStatus->carte_pos_cmd.a = dir.a;
		    emcmotStatus->carte_pos_cmd.b = dir.b;
		    emcmotStatus->carte_pos_cmd.c = dir.c;
		}
	    }

            if (tpJointSegmentsQueued(&emcmotInternal->coord_tp)) {
                /* an external offset cannot ride on a joint interpolated
                   segment: its joints were solved without one, and the
                   queue refused the segment while one was applied.  A
                   request that arrives while one is queued waits here,
                   unplanned, and ramps in at its own limits once the last
                   joint segment is done, instead of landing as a step at
                   the segment's ends */
            } else if (axis_update_coord_with_bound(pcmd_p, servo_period)) {
                ext_offset_coord_limit = 1;
            } else {
                ext_offset_coord_limit = 0;
            }

	    /* OUTPUT KINEMATICS - convert to joints in local array, or
	       hold the joints a joint interpolated segment ended on while
	       the planner stays at the point they put the machine on */
	    if (joint_end_fresh) {
		EmcPose at = emcmotStatus->carte_pos_cmd;
		joint_hold_valid = 0;
		/* the segment ends on the pose its joints were solved for,
		   which their forward places within canon's rounding */
		if (kinematicsForward(positions, &at, &fflags, &iflags) == 0
		    && carte_pos_within(&at, &emcmotStatus->carte_pos_cmd, 1e-6)) {
		    for (joint_num = 0; joint_num < EMCMOT_MAX_JOINTS; joint_num++) {
			joint_hold[joint_num] = positions[joint_num];
		    }
		    joint_hold_pose = emcmotStatus->carte_pos_cmd;
		    joint_hold_valid = 1;
		}
	    }
	    if (joint_hold_valid
		&& same_carte_pos(&joint_hold_pose, &emcmotStatus->carte_pos_cmd)) {
		for (joint_num = 0; joint_num < EMCMOT_MAX_JOINTS; joint_num++) {
		    positions[joint_num] = joint_hold[joint_num];
		}
		result = 0;
	    } else {
		joint_hold_valid = 0;
		result = kinematicsInverse(&emcmotStatus->carte_pos_cmd, positions,
		    &iflags, &fflags);
	    }
	    }
	    if(result == 0)
	    {
		/* copy to joint structures and spline them up */
		for (joint_num = 0; joint_num < NO_OF_KINS_JOINTS; joint_num++) {
		    if(!isfinite(positions[joint_num]))
		    {
                       reportError(_("kinematicsInverse gave non-finite joint location on joint %d"),
                           joint_num);
                       SET_MOTION_ERROR_FLAG(1);
                       emcmotInternal->enabling = 0;
                       break;
		    }
		    /* point to joint struct */
		    joint = &joints[joint_num];
		    joint->coarse_pos = positions[joint_num];
		    /* spline joints up-- note that we may be adding points
		       that fail soft limits, but we'll abort at the end of
		       this cycle so it doesn't really matter */
		    cubicAddPoint(&(joint->cubic), joint->coarse_pos);
		}
		/* a non-finite joint left joint 0 without its point, so the
		   loop would ask for it forever and hang the servo thread */
		if (joint_num < NO_OF_KINS_JOINTS) {
		    break;
		}
	    }
	    else
	    {
	       reportError(_("kinematicsInverse failed"));
	       SET_MOTION_ERROR_FLAG(1);
	       emcmotInternal->enabling = 0;
	       break;
	    }

	    /* END OF OUTPUT KINS */
	} // while
	/* there is data in the interpolators */
	/* run interpolation */
	for (joint_num = 0; joint_num < NO_OF_KINS_JOINTS; joint_num++) {
	    /* point to joint struct */
	    joint = &joints[joint_num];
	    /* interpolate to get new position and velocity */
		joint->pos_cmd = cubicInterpolate(&(joint->cubic), 0, &(joint->vel_cmd), &(joint->acc_cmd),  &(joint->jerk_cmd));
	}

	/* Use accurate jerk values from TP output for identity kinematics only.
	 * For KINEMATICS_BOTH (non-trivial joint mapping), joint indices don't
	 * necessarily correspond to XYZ axes, so keep cubic interpolator values.
	 */
	if (emcmotStatus->planner_type == 1
	    && emcmotConfig->kinType == KINEMATICS_IDENTITY) {
	    double path_jerk = emcmotStatus->current_jerk;
	    PmCartesian dir = emcmotStatus->current_dir;
	    if (NO_OF_KINS_JOINTS >= 1) joints[0].jerk_cmd = path_jerk * dir.x;
	    if (NO_OF_KINS_JOINTS >= 2) joints[1].jerk_cmd = path_jerk * dir.y;
	    if (NO_OF_KINS_JOINTS >= 3) joints[2].jerk_cmd = path_jerk * dir.z;
	}

	/* report motion status */
	SET_MOTION_INPOS_FLAG(0);
	if (tpIsDone(&emcmotInternal->coord_tp)) {
	    SET_MOTION_INPOS_FLAG(1);
	}
	break;

    case EMCMOT_MOTION_TELEOP:
        teleop_joint_cap(servo_period);
        ext_offset_teleop_limit = axis_calc_motion(servo_period);
        if (!ext_offset_teleop_limit) {
            ext_offset_coord_limit = 0; //in case was set in prior coord motion
        }

        axis_sync_carte_pos_to_teleop_tp(+1, pcmd_p); // teleop

	if ( axis_jog_is_active() ) {
	    /* is any limit disabled for this move? */
	    if ( emcmotStatus->overrideLimitMask ) {
		emcmotInternal->overriding = 1;
	    }
	}

	/* the next position then gets run through the inverse kins,
	    to compute the next positions of the joints */

	/* OUTPUT KINEMATICS - convert to joints in local array */
	result = kinematicsInverse(&emcmotStatus->carte_pos_cmd, positions, &iflags, &fflags);

	/* copy to joint structures and spline them up */
	if(result == 0)
	{
	    for (joint_num = 0; joint_num < NO_OF_KINS_JOINTS; joint_num++) {
		if(!isfinite(positions[joint_num]))
		{
		   reportError(_("kinematicsInverse gave non-finite joint location on joint %d"),
		         joint_num);
		   SET_MOTION_ERROR_FLAG(1);
		   emcmotInternal->enabling = 0;
		   break;
		}
		/* point to joint struct */
		joint = &joints[joint_num];
		joint->coarse_pos = positions[joint_num];
		/* spline joints up-- note that we may be adding points
		       that fail soft limits, but we'll abort at the end of
		       this cycle so it doesn't really matter */
		cubicAddPoint(&(joint->cubic), joint->coarse_pos);
		/* interpolate to get new position and velocity */
		joint->pos_cmd = cubicInterpolate(&(joint->cubic), 0, &(joint->vel_cmd), &(joint->acc_cmd),  &(joint->jerk_cmd));
	    }
	}
	else
	{
	   reportError(_("kinematicsInverse failed"));
	   SET_MOTION_ERROR_FLAG(1);
	   emcmotInternal->enabling = 0;
	   break;
	}


	/* END OF OUTPUT KINS */

	/* if overriding is true and the jog is complete, the limits should be re-enabled */
	if ( ( emcmotInternal->overriding ) && ( !axis_jog_is_active() ) ) {
	    emcmotStatus->overrideLimitMask = 0;
	    emcmotInternal->overriding = 0;
	}

	/* end of teleop mode */

	break;

    case EMCMOT_MOTION_DISABLED:
	/* set position commands to match feedbacks, this avoids
	   disturbances and/or following errors when enabling */
	emcmotStatus->carte_pos_cmd = emcmotStatus->carte_pos_fb;
	for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
	    /* point to joint struct */
	    joint = &joints[joint_num];
	    /* save old command */
	    joint->pos_cmd = joint->pos_fb;
	    /* set joint velocity and acceleration to zero */
	    joint->vel_cmd = 0.0;
	    joint->acc_cmd = 0.0;
	}

	break;
    default:
	break;
    }
    /* check command against soft limits */
    /* This is a backup check, it should be impossible to command
	a move outside the soft limits.  However there is at least
	two cases that isn't caught upstream:
	1) if an arc has both endpoints inside the limits, but the curve extends outside,
	2) if homing params are wrong then after homing joint pos_cmd are outside,
	the upstream checks will pass it.
    */
    for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
	/* point to joint data */
	joint = &joints[joint_num];
	
	/* Zero values */
	joint_limit[joint_num][0] = 0;
	joint_limit[joint_num][1] = 0;
	
	/* skip inactive or unhomed axes */
	if ((!GET_JOINT_ACTIVE_FLAG(joint)) || (!get_homed(joint_num))) {
	    continue;
        }

	/* check for soft limits */
	if (joint->pos_cmd > joint->max_pos_limit + 0.000000000001) {
	    joint_limit[joint_num][1] = 1;
            onlimit = 1;
        }
        else if (joint->pos_cmd < joint->min_pos_limit - 0.000000000001) {
	    joint_limit[joint_num][0] = 1;
            onlimit = 1;
        }
    }
    if ( onlimit ) {
	if ( ! emcmotStatus->on_soft_limit ) {
        /* Unexpectedly hit a joint soft limit.
        ** Possible causes:
        **  1) a joint positional limit was reduced by an INI halpin
        **     (like ini.N.max_limit) -- undetected by trajectory planning
        **     including simple_tp
        **  2) issues like https://github.com/LinuxCNC/linuxcnc/issues/80
        **  3) kins module misbehavior
        **  4) poorly tuned servo motion (not detected by ferror settings)
        **
        ** Non-identity kins can often be switched to joint mode to recover
        ** using the '$' shortcut provided by the gui.
        ** Guis may not provide a means to recover for identity kins except
        ** by unhoming/jogging/rehoming.  (For trivkins, using kinstype=both
        ** can be used as a workaround).
        **
        */
	    for (joint_num = 0; joint_num < emcmotConfig->numJoints; joint_num++) {
	        if (joint_limit[joint_num][0] == 1) {
                    joint = &joints[joint_num];
                    reportError(_("Exceeded NEGATIVE soft limit (%.5f) on joint %d\n"),
                                  joint->min_pos_limit, joint_num);
                    if (emcmotConfig->kinType == KINEMATICS_IDENTITY) {
                        reportError(_("Joint must be unhomed, jogged into limits, rehomed"));
                    } else {
                        reportError(_("Hint: switch to joint mode to jog off soft limit"));
                    }
                } else if (joint_limit[joint_num][1] == 1) {
                    joint = &joints[joint_num];
                    reportError(_("Exceeded POSITIVE soft limit (%.5f) on joint %d\n"),
                                  joint->max_pos_limit,joint_num);
                    if (emcmotConfig->kinType == KINEMATICS_IDENTITY) {
                        reportError(_("Joint must be unhomed, jogged into limits, rehomed"));
                    } else {
                        reportError(_("Hint: switch to joint mode to jog off soft limit"));
                    }
                }
	    }
	    SET_MOTION_ERROR_FLAG(1);
	    emcmotStatus->on_soft_limit = 1;
	}
    } else {
	emcmotStatus->on_soft_limit = 0;
    }
    if (   emcmotInternal->teleoperating
        && GET_MOTION_TELEOP_FLAG()
        && emcmotStatus->on_soft_limit ) {
        SET_MOTION_ERROR_FLAG(1);
        axis_jog_abort_all(1);
    }
    if (ext_offset_teleop_limit || ext_offset_coord_limit) {
        hal_set_bool(emcmot_hal_data->eoffset_limited, 1);
    } else {
        hal_set_bool(emcmot_hal_data->eoffset_limited, 0);
    }
} // get_pos_cmds()

/* NOTES:  These notes are just my understanding of how things work.

There are seven sets of position information.

1) emcmotStatus->carte_pos_cmd
2) emcmotStatus->joints[n].coarse_pos
3) emcmotStatus->joints[n].pos_cmd
4) emcmotStatus->joints[n].motor_pos_cmd
5) emcmotStatus->joints[n].motor_pos_fb
6) emcmotStatus->joints[n].pos_fb
7) emcmotStatus->carte_pos_fb

Their exact contents and meaning are as follows:

1) This is the desired position, in Cartesean coordinates.  It is
   updated at the traj rate, not the servo rate.
   In coord mode, it is determined by the traj planner
   In teleop mode, it is determined by the traj planner?
   In free mode, it is not used, since free mode motion takes
     place in joint space, not cartesean space.  It may be
     displayed by the GUI however, so it is updated by
     applying forward kins to (2), unless forward kins are
     not available, in which case it is copied from (7).

2) This is the desired position, in joint coordinates, but
   before interpolation.  It is updated at the traj rate, not
   the servo rate..
   In coord mode, it is generated by applying inverse kins to (1)
   In teleop mode, it is generated by applying inverse kins to (1)
   In free mode, it is not used, since the free mode planner generates
     a new (3) position every servo period without interpolation.
     However, it is used indirectly by GUIs, so it is copied from (3).

3) This is the desired position, in joint coords, after interpolation.
   A new set of these coords is generated every servo period.
   In coord mode, it is generated from (2) by the interpolator.
   In teleop mode, it is generated from (2) by the interpolator.
   In free mode, it is generated by the simple free mode traj planner.

4) This is the desired position, in motor coords.  Motor coords are
   generated by adding backlash compensation, lead screw error
   compensation, and offset (for homing) to (3).
   It is generated the same way regardless of the mode, and is the
   output to the PID loop or other position loop.

5) This is the actual position, in motor coords.  It is the input from
   encoders or other feedback device (or from virtual encoders on open
   loop machines).  It is "generated" by reading the feedback device.

6) This is the actual position, in joint coordinates.  It is generated
   by subtracting offset, lead screw error compensation, and backlash
   compensation from (5).  It is generated the same way regardless of
   the operating mode.

7) This is the actual position, in Cartesean coordinates.  It is updated
   at the traj rate, not the servo rate.
   OLD VERSION:
   In the old version, there are four sets of code to generate actualPos.
   One for each operating mode, and one for when motion is disabled.
   The code for coord and teleop modes is identical.  The code for free
   mode is somewhat different, in particular to deal with the case where
   one or more axes are not homed.  The disabled code is quite similar,
   but not identical, to the coord mode code.  In general, the code
   calculates actualPos by applying the forward kins to (6).  However,
   where forward kins are not available, actualPos is either copied
   from (1) (assumes no following error), or simply left alone.
   These special cases are handled differently for each operating mode.
   NEW VERSION:
   I would like to both simplify and relocate this.  As far as I can
   tell, actualPos should _always_ be the best estimate of the actual
   machine position in Cartesean coordinates.  So it should always be
   calculated the same way.
   In addition to always using the same code to calculate actualPos,
   I want to move that code.  It is really a feedback calculation, and
   as such it belongs with the rest of the feedback calculations early
   in control.c, not as part of the output generation code as it is now.
   Ideally, actualPos would always be calculated by applying forward
   kinematics to (6).  However, forward kinematics may not be available,
   or they may be unusable because one or more axes aren't homed.  In
   that case, the options are: A) fake it by copying (1), or B) admit
   that we don't really know the Cartesean coordinates, and simply
   don't update actualPos.  Whatever approach is used, I can see no
   reason not to do it the same way regardless of the operating mode.
   I would propose the following:  If there are forward kins, use them,
   unless they don't work because of unhomed axes or other problems,
   in which case do (B).  If no forward kins, do (A), since otherwise
   actualPos would _never_ get updated.

*/

static void compute_screw_comp(void)
{
    int joint_num;
    emcmot_joint_t *joint;
    emcmot_comp_t *comp;
    double dpos;
    double a_max, v_max, v, s_to_go, ds_stop, ds_vel, ds_acc, dv_acc;


    /* compute the correction */
    for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
        /* point to joint struct */
        joint = &joints[joint_num];
	if (!GET_JOINT_ACTIVE_FLAG(joint)) {
	    /* if joint is not active, skip it */
	    continue;
	}
	/* point to compensation data */
	comp = &(joint->comp);
	if ( comp->entries > 0 ) {
	    /* there is data in the comp table, use it */
	    /* first make sure we're in the right spot in the table */
	    while ( joint->pos_cmd < comp->entry->nominal ) {
		comp->entry--;
	    }
	    while ( joint->pos_cmd >= (comp->entry+1)->nominal ) {
		comp->entry++;
	    }
	    /* now interpolate */
	    dpos = joint->pos_cmd - comp->entry->nominal;
	    if (joint->vel_cmd > 0.0) {
	        /* moving "up". apply forward screw comp */
		joint->backlash_corr = comp->entry->fwd_trim +
					comp->entry->fwd_slope * dpos;
	    } else if (joint->vel_cmd < 0.0) {
	        /* moving "down". apply reverse screw comp */
		joint->backlash_corr = comp->entry->rev_trim +
					comp->entry->rev_slope * dpos;
	    } else {
		/* not moving, use whatever was there before */
	    }
	} else {
	    /* no compensation data, just use +/- 1/2 of backlash */
	    /** FIXME: this can actually be removed - if the user space code
		sends a single compensation entry with any nominal value,
		and with fwd_trim = +0.5 times the backlash value, and
		rev_trim = -0.5 times backlash, the above screw comp code
		will give exactly the same result as this code. */
	    /* determine which way the compensation should be applied */
	    if (joint->vel_cmd > 0.0) {
	        /* moving "up". apply positive backlash comp */
		joint->backlash_corr = 0.5 * joint->backlash;
	    } else if (joint->vel_cmd < 0.0) {
	        /* moving "down". apply negative backlash comp */
		joint->backlash_corr = -0.5 * joint->backlash;
	    } else {
		/* not moving, use whatever was there before */
	    }
	}
	/* at this point, the correction has been computed, but
	   the value may make abrupt jumps on direction reversal */
    /*
     * 07/09/2005 - S-curve implementation by Bas Laarhoven
     *
     * Implementation:
     *   Generate a ramped velocity profile for backlash or screw error comp.
     *   The velocity is ramped up to the maximum speed setting (if possible),
     *   using the maximum acceleration setting.
     *   At the end, the speed is ramped dowm using the same acceleration.
     *   The algorithm keeps looking ahead. Depending on the distance to go,
     *   the speed is increased, kept constant or decreased.
     *
     * Limitations:
     *   Since the compensation adds up to the normal movement, total
     *   acceleration and total velocity may exceed maximum settings!
     *   Currently this is limited to 150% by implementation.
     *   To fix this, the calculations in get_pos_cmd should include
     *   information from the backlash correction. This makes things
     *   rather complicated and it might be better to implement the
     *   backlash compensation at another place to prevent this kind
     *   of interaction.
     *   More testing under different circumstances will show if this
     *   needs a more complicate solution.
     *   For now this implementation seems to generate smoother
     *   movements and less following errors than the original code.
     */

	/* Limit maximum acceleration and velocity 'overshoot'
	 * to 150% of the maximum settings.
	 * The TP and backlash shouldn't use more than 100%
	 * (together) but this requires some interaction that
	 * isn't implemented yet.
	 */
        v_max = 0.5 * joint->vel_limit * emcmotStatus->net_feed_scale;
        a_max = 0.5 * joint->acc_limit;
        v = joint->backlash_vel;
        if (joint->backlash_corr >= joint->backlash_filt) {
            s_to_go = joint->backlash_corr - joint->backlash_filt; /* abs val */
            if (s_to_go > 0) {
                // off target, need to move
                ds_vel  = v * servo_period;           /* abs val */
                dv_acc  = a_max * servo_period;       /* abs val */
                ds_stop = 0.5 * (v + dv_acc) *
		                (v + dv_acc) / a_max; /* abs val */
                if (s_to_go <= ds_stop + ds_vel) {
                    // ramp down
                    if (v > dv_acc) {
                        // decellerate one period
                        ds_acc = 0.5 * dv_acc * servo_period; /* abs val */
                        joint->backlash_vel  -= dv_acc;
                        joint->backlash_filt += ds_vel - ds_acc;
                    } else {
                        // last step to target
                        joint->backlash_vel  = 0.0;
                        joint->backlash_filt = joint->backlash_corr;
                    }
                } else {
                    if (v + dv_acc > v_max) {
                        dv_acc = v_max - v;                /* abs val */
                    }
                    ds_acc  = 0.5 * dv_acc * servo_period; /* abs val */
                    ds_stop = 0.5 * (v + dv_acc) *
                                    (v + dv_acc) / a_max;  /* abs val */
                    if (s_to_go > ds_stop + ds_vel + ds_acc) {
                        // ramp up
                       joint->backlash_vel  += dv_acc;
                       joint->backlash_filt += ds_vel + ds_acc;
                    } else {
                       // constant velocity
                       joint->backlash_filt += ds_vel;
                    }
                }
            } else if (s_to_go < 0) {
                // safely handle overshoot (should not occur)
               joint->backlash_vel = 0.0;
               joint->backlash_filt = joint->backlash_corr;
            }
        } else {  /* joint->backlash_corr < 0.0 */
            s_to_go = joint->backlash_filt - joint->backlash_corr; /* abs val */
            if (s_to_go > 0) {
                // off target, need to move
                ds_vel  = -v * servo_period;          /* abs val */
                dv_acc  = a_max * servo_period;       /* abs val */
                ds_stop = 0.5 * (v - dv_acc) *
			        (v - dv_acc) / a_max; /* abs val */
                if (s_to_go <= ds_stop + ds_vel) {
                    // ramp down
                    if (-v > dv_acc) {
                        // decellerate one period
                        ds_acc = 0.5 * dv_acc * servo_period; /* abs val */
                        joint->backlash_vel  += dv_acc;   /* decrease */
                        joint->backlash_filt -= ds_vel - ds_acc;
                    } else {
                        // last step to target
                        joint->backlash_vel = 0.0;
                        joint->backlash_filt = joint->backlash_corr;
                    }
                } else {
                    if (-v + dv_acc > v_max) {
                        dv_acc = v_max + v;               /* abs val */
                    }
                    ds_acc = 0.5 * dv_acc * servo_period; /* abs val */
                    ds_stop = 0.5 * (v - dv_acc) *
                                    (v - dv_acc) / a_max; /* abs val */
                    if (s_to_go > ds_stop + ds_vel + ds_acc) {
                        // ramp up
                        joint->backlash_vel  -= dv_acc;   /* increase */
                        joint->backlash_filt -= ds_vel + ds_acc;
                    } else {
                        // constant velocity
                        joint->backlash_filt -= ds_vel;
                    }
                }
            } else if (s_to_go < 0) {
                // safely handle overshoot (should not occur)
                joint->backlash_vel = 0.0;
                joint->backlash_filt = joint->backlash_corr;
            }
        }
        /* backlash (and motor offset) will be applied to output later */
        /* end of joint loop */
    }
}

/*! \todo FIXME - once the HAL refactor is done so that metadata isn't stored
   in shared memory, I want to seriously consider moving some of the
   structures into the HAL memory block.  This will eliminate most of
   this useless copying, and make nearly everything accessible to
   halscope and halmeter for debugging.
*/

static void output_to_hal(void)
{
    int joint_num, spindle_num;
    double inch_mult;
    emcmot_joint_t *joint;
    joint_hal_t *joint_data;
    static int old_motion_index[EMCMOT_MAX_SPINDLES] = {0};
    static int old_hal_index[EMCMOT_MAX_SPINDLES] = {0};

    /* output machine info to HAL for scoping, etc */
    hal_set_bool(emcmot_hal_data->motion_enabled, GET_MOTION_ENABLE_FLAG());
    hal_set_bool(emcmot_hal_data->in_position, GET_MOTION_INPOS_FLAG());
    hal_set_bool(emcmot_hal_data->coord_mode, GET_MOTION_COORD_FLAG());
    hal_set_bool(emcmot_hal_data->teleop_mode, GET_MOTION_TELEOP_FLAG());
    hal_set_bool(emcmot_hal_data->coord_error, GET_MOTION_ERROR_FLAG());
    hal_set_bool(emcmot_hal_data->on_soft_limit, emcmotStatus->on_soft_limit);

    /* Performance Metadata */
    hal_set_real(emcmot_hal_data->interp_feedrate, emcmotStatus->tag.fields_float[GM_FIELD_FLOAT_FEED]);

    /* Line and Motion Type (implicitly casted to integer for sint HAL pins) */
    hal_set_sint(emcmot_hal_data->interp_line_number, emcmotStatus->tag.fields[GM_FIELD_LINE_NUMBER]);
    hal_set_sint(emcmot_hal_data->interp_motion_type, emcmotStatus->tag.fields[GM_FIELD_MOTION_MODE]);
    hal_set_bool(emcmot_hal_data->iscircle, (emcmotStatus->tag.packed_flags & (1UL << GM_FLAG_IS_CIRCLE)) != 0);
    switch (emcmotStatus->motionType) {
        case EMC_MOTION_TYPE_FEED: //fall thru
        case EMC_MOTION_TYPE_ARC:
            if (emcmotStatus->tag.packed_flags & 1 << GM_FLAG_UNITS) {
                inch_mult = 1;
            } else {
                inch_mult = 1 / 25.4;
            }
            hal_set_real(emcmot_hal_data->feed_upm, emcmotStatus->tag.fields_float[GM_FIELD_FLOAT_FEED]
                                                    * emcmotStatus->net_feed_scale);
            hal_set_real(emcmot_hal_data->feed_inches_per_minute, hal_get_real(emcmot_hal_data->feed_upm) * inch_mult);
            hal_set_real(emcmot_hal_data->feed_inches_per_second, hal_get_real(emcmot_hal_data->feed_inches_per_minute) / 60);
            hal_set_real(emcmot_hal_data->feed_mm_per_minute, hal_get_real(emcmot_hal_data->feed_inches_per_minute) * 25.4);
            hal_set_real(emcmot_hal_data->feed_mm_per_second, hal_get_real(emcmot_hal_data->feed_mm_per_minute) / 60);
            break;
        default:
            hal_set_real(emcmot_hal_data->feed_upm, 0);
            hal_set_real(emcmot_hal_data->feed_inches_per_minute, 0);
            hal_set_real(emcmot_hal_data->feed_inches_per_second, 0);
            hal_set_real(emcmot_hal_data->feed_mm_per_minute, 0);
            hal_set_real(emcmot_hal_data->feed_mm_per_second, 0);
    }

    for (spindle_num = 0; spindle_num < emcmotConfig->numSpindles; spindle_num++){
        double speed;
		if(emcmotStatus->spindle_status[spindle_num].css_factor) {
			double denom = fabs(emcmotStatus->spindle_status[spindle_num].xoffset
								- emcmotStatus->carte_pos_cmd.tran.x);
			double maxpositive;
			if(denom > 0) speed = emcmotStatus->spindle_status[spindle_num].css_factor / denom;
			else speed = emcmotStatus->spindle_status[spindle_num].speed;

			speed = speed * emcmotStatus->spindle_status[spindle_num].net_scale;
				maxpositive = fabs(emcmotStatus->spindle_status[spindle_num].speed);
				// cap speed to G96 D...
				if(speed < -maxpositive)
					speed = -maxpositive;
				if(speed > maxpositive)
					speed = maxpositive;
		} else {
			speed = emcmotStatus->spindle_status[spindle_num].speed *
					emcmotStatus->spindle_status[spindle_num].net_scale;
		}

        // Limit to spindle velocity limits
        if (speed > 0){
            if (speed > emcmotStatus->spindle_status[spindle_num].max_pos_speed) {
                speed = emcmotStatus->spindle_status[spindle_num].max_pos_speed;
            } else if (speed < emcmotStatus->spindle_status[spindle_num].min_pos_speed) {
                speed = emcmotStatus->spindle_status[spindle_num].min_pos_speed;
            }
        } else if (speed < 0) {
            if (speed < emcmotStatus->spindle_status[spindle_num].min_neg_speed) {
                speed = emcmotStatus->spindle_status[spindle_num].min_neg_speed;
            } else if (speed > emcmotStatus->spindle_status[spindle_num].max_neg_speed) {
                speed = emcmotStatus->spindle_status[spindle_num].max_neg_speed;
            }
        }

	hal_set_real(emcmot_hal_data->spindle[spindle_num].spindle_speed_out, speed);
	hal_set_real(emcmot_hal_data->spindle[spindle_num].spindle_speed_out_rps, speed/60.);
	hal_set_real(emcmot_hal_data->spindle[spindle_num].spindle_speed_out_abs, fabs(speed));
	hal_set_real(emcmot_hal_data->spindle[spindle_num].spindle_speed_out_rps_abs, fabs(speed / 60));
	hal_set_bool(emcmot_hal_data->spindle[spindle_num].spindle_on, (emcmotStatus->spindle_status[spindle_num].state) != 0);
	hal_set_bool(emcmot_hal_data->spindle[spindle_num].spindle_forward, speed > 0);
	hal_set_bool(emcmot_hal_data->spindle[spindle_num].spindle_reverse, speed < 0);
	hal_set_bool(emcmot_hal_data->spindle[spindle_num].spindle_brake, emcmotStatus->spindle_status[spindle_num].brake != 0);
        // What is this for? Docs don't say
        hal_set_real(emcmot_hal_data->spindle[spindle_num].spindle_speed_cmd_rps,
				emcmotStatus->spindle_status[spindle_num].speed / 60.);
    }

    hal_set_sint(emcmot_hal_data->program_line, emcmotStatus->id);
    hal_set_bool(emcmot_hal_data->tp_reverse, emcmotStatus->reverse_run);
    hal_set_sint(emcmot_hal_data->motion_type, emcmotStatus->motionType);
    hal_set_real(emcmot_hal_data->distance_to_go, emcmotStatus->distance_to_go);
    if(GET_MOTION_COORD_FLAG()) {
        hal_set_real(emcmot_hal_data->current_vel, emcmotStatus->current_vel);
        hal_set_real(emcmot_hal_data->requested_vel, emcmotStatus->requested_vel);
    } else if (GET_MOTION_TELEOP_FLAG()) {
        emcmotStatus->current_vel = hal_set_real(emcmot_hal_data->current_vel, axis_get_compound_velocity());
        hal_set_real(emcmot_hal_data->requested_vel, 0.0);
    } else {
        int i;
        double v2 = 0.0;
        for(i=0; i < ALL_JOINTS; i++)
            if(GET_JOINT_ACTIVE_FLAG(&(joints[i])) && joints[i].free_tp.active)
                v2 += joints[i].vel_cmd * joints[i].vel_cmd;
        if(v2 > 0.0)
            emcmotStatus->current_vel = hal_set_real(emcmot_hal_data->current_vel, sqrt(v2));
        else
            emcmotStatus->current_vel = hal_set_real(emcmot_hal_data->current_vel, 0.0);
        hal_set_real(emcmot_hal_data->requested_vel, 0.0);
    }

    /* These params can be used to examine any internal variable. */
    /* Change the following lines to assign the variable you want to observe
       to one of the debug parameters.  You can also comment out these lines
       and copy elsewhere if you want to observe an automatic variable that
       isn't in scope here. */
    hal_set_bool(emcmot_hal_data->debug_bool_0, joints[1].free_tp.active);
    hal_set_bool(emcmot_hal_data->debug_bool_1, emcmotStatus->enables_new & AF_ENABLED);
    hal_set_real(emcmot_hal_data->debug_real_0, emcmotStatus->spindle_status[0].speed);
    hal_set_real(emcmot_hal_data->debug_real_1, emcmotStatus->spindleSync);
    hal_set_real(emcmot_hal_data->debug_real_2, emcmotStatus->vel);
    hal_set_real(emcmot_hal_data->debug_real_3, emcmotStatus->spindle_status[0].net_scale);
    hal_set_sint(emcmot_hal_data->debug_sint_0, emcmotStatus->overrideLimitMask);
    hal_set_sint(emcmot_hal_data->debug_sint_1, emcmotStatus->tcqlen);

    /* two way handshaking for the spindle encoder */
    for (spindle_num = 0; spindle_num < emcmotConfig->numSpindles; spindle_num++){
		if(emcmotStatus->spindle_status[spindle_num].spindle_index_enable
				&& !old_motion_index[spindle_num]) {
			hal_set_bool(emcmot_hal_data->spindle[spindle_num].spindle_index_enable, 1);
			rtapi_print_msg(RTAPI_MSG_DBG, "setting index-enable on spindle %d\n", spindle_num);
		}

		if(!hal_get_bool(emcmot_hal_data->spindle[spindle_num].spindle_index_enable)
				&& old_hal_index[spindle_num]) {
			emcmotStatus->spindle_status[spindle_num].spindle_index_enable = 0;
		}

		old_motion_index[spindle_num] =
				emcmotStatus->spindle_status[spindle_num].spindle_index_enable;
		old_hal_index[spindle_num] =
				hal_get_bool(emcmot_hal_data->spindle[spindle_num].spindle_index_enable);
    }

    hal_set_real(emcmot_hal_data->tooloffset_x, emcmotStatus->tool_offset.tran.x);
    hal_set_real(emcmot_hal_data->tooloffset_y, emcmotStatus->tool_offset.tran.y);
    hal_set_real(emcmot_hal_data->tooloffset_z, emcmotStatus->tool_offset.tran.z);
    hal_set_real(emcmot_hal_data->tooloffset_a, emcmotStatus->tool_offset.a);
    hal_set_real(emcmot_hal_data->tooloffset_b, emcmotStatus->tool_offset.b);
    hal_set_real(emcmot_hal_data->tooloffset_c, emcmotStatus->tool_offset.c);
    hal_set_real(emcmot_hal_data->tooloffset_u, emcmotStatus->tool_offset.u);
    hal_set_real(emcmot_hal_data->tooloffset_v, emcmotStatus->tool_offset.v);
    hal_set_real(emcmot_hal_data->tooloffset_w, emcmotStatus->tool_offset.w);

    /* output joint info to HAL for scoping, etc */
    for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
	/* point to joint struct */
	joint = &joints[joint_num];
	joint_data = &(emcmot_hal_data->joint[joint_num]);

	/* apply backlash and motor offset to output */
	joint->motor_pos_cmd =
	    joint->pos_cmd + joint->backlash_filt + joint->motor_offset;
	/* point to HAL data */
	/* write to HAL pins */
	hal_set_real(joint_data->motor_offset, joint->motor_offset);
	hal_set_real(joint_data->motor_pos_cmd, joint->motor_pos_cmd);
	hal_set_real(joint_data->joint_pos_cmd, joint->pos_cmd);
	hal_set_real(joint_data->joint_pos_fb, joint->pos_fb);
	hal_set_bool(joint_data->amp_enable, GET_JOINT_ENABLE_FLAG(joint));

	hal_set_real(joint_data->coarse_pos_cmd, joint->coarse_pos);
	hal_set_real(joint_data->joint_vel_cmd, joint->vel_cmd);
	hal_set_real(joint_data->joint_acc_cmd, joint->acc_cmd);
	hal_set_real(joint_data->joint_jerk_cmd, joint->jerk_cmd);
	hal_set_real(joint_data->backlash_corr, joint->backlash_corr);
	hal_set_real(joint_data->backlash_filt, joint->backlash_filt);
	hal_set_real(joint_data->backlash_vel, joint->backlash_vel);
	hal_set_real(joint_data->f_error, joint->ferror);
	hal_set_real(joint_data->f_error_lim, joint->ferror_limit);

	hal_set_real(joint_data->free_pos_cmd, joint->free_tp.pos_cmd);
	hal_set_real(joint_data->free_vel_lim, joint->free_tp.max_vel);
	hal_set_bool(joint_data->free_tp_enable, joint->free_tp.enable);
	hal_set_bool(joint_data->kb_jjog_active, joint->kb_jjog_active);
	hal_set_bool(joint_data->wheel_jjog_active, joint->wheel_jjog_active);

	hal_set_bool(joint_data->active, GET_JOINT_ACTIVE_FLAG(joint));
	hal_set_bool(joint_data->in_position, GET_JOINT_INPOS_FLAG(joint));
	hal_set_bool(joint_data->error, GET_JOINT_ERROR_FLAG(joint));
	hal_set_bool(joint_data->phl, GET_JOINT_PHL_FLAG(joint));
	hal_set_bool(joint_data->nhl, GET_JOINT_NHL_FLAG(joint));
	hal_set_bool(joint_data->f_errored, GET_JOINT_FERROR_FLAG(joint));
	hal_set_bool(joint_data->faulted, GET_JOINT_FAULT_FLAG(joint));

        // conditionally remove outstanding requests to unlock rotaries:
        if  ( !GET_MOTION_ENABLE_FLAG() && (joint_is_lockable(joint_num))) {
             hal_set_bool(joint_data->unlock, 0);
        }

	if (IS_EXTRA_JOINT(joint_num) && get_homed(joint_num)) {
	    // passthru posthome_cmd with motor_offset
	    // to hal pin: joint.N.motor-pos-cmd
	    extrajoint_hal_t *ejoint_data;
	    int e = joint_num - NO_OF_KINS_JOINTS;
	    ejoint_data = &(emcmot_hal_data->ejoint[e]);
	    hal_set_real(joint_data->motor_pos_cmd, hal_get_real(ejoint_data->posthome_cmd)
	                                 + joint->motor_offset);
	    continue;
	}
    } // for joint_num

    axis_output_to_hal(pcmd_p);

    hal_set_bool(emcmot_hal_data->jog_is_active, axis_jog_is_active() || joint_jog_is_active());
    hal_set_sint(emcmot_hal_data->jog_frame, emcmotStatus->jog_frame);

}

static double frame_entry(const PmCartesian *c, int k)
{
    return (k == 0) ? c->x : (k == 1) ? c->y : c->z;
}

/* Whether the work frame of the type in force turns with any joint: a
   rotary table, or a work spindle, under a tool centre point type.  A
   property of the type, so worked out once per type, by turning each
   joint a little from where the machine is. */
static int work_frame_turns(double *joint_pos, const PmRotationMatrix *work)
{
    PmRotationMatrix turned;
    const PmCartesian *w[3] = { &work->x, &work->y, &work->z };
    const PmCartesian *u[3] = { &turned.x, &turned.y, &turned.z };
    int j, a, k, turns = 0;

    for (j = 0; j < NO_OF_KINS_JOINTS && !turns; j++) {
        joint_pos[j] += 7.0;
        if (kinematicsWorkFrame(joint_pos, &turned, &fflags) == 0) {
            for (a = 0; a < 3; a++) {
                for (k = 0; k < 3; k++) {
                    if (fabs(frame_entry(u[a], k) - frame_entry(w[a], k)) > 1e-9) { turns = 1; }
                }
            }
        }
        joint_pos[j] -= 7.0;
    }
    return turns;
}

/* The type that follows the part, the module's working transform, or -1
   where the module declares none. */
static int primary_kins_type(void)
{
    int k, f;

    for (k = 0; k < SWITCHKINS_MAX_TYPES; k++) {
        f = emcmotStatus->switchkins_flags[k];
        if (f >= 0 && (f & KINSTYPE_PRIMARY)) { return k; }
    }
    return -1;
}

/* The commanded joints as the primary type reads them, where the tool
   stands against the part: the commanded position itself on that type, or
   where no type is declared primary, and the primary type's forward under
   any other.  A display draws the tool there, so under the machine frame
   type G13.1 selects it is on the part as under the tool centre point
   type, and a switch between them moves nothing.  Where the forward fails
   the last answer stands. */
static void update_part_pos(void)
{
    double joint_pos[EMCMOT_MAX_JOINTS] = {0,};
    KINEMATICS_FORWARD_FLAGS ff = 0;
    KINEMATICS_INVERSE_FLAGS inv = 0;
    /* the last answer is the estimate an iterative forward starts from */
    EmcPose pos = emcmotStatus->part_pos_cmd;
    int j, primary = primary_kins_type();

    if (primary < 0 || primary == switchkins_type || !kinematicsForwardOf) {
        emcmotStatus->part_pos_cmd = emcmotStatus->carte_pos_cmd;
        return;
    }
    for (j = 0; j < NO_OF_KINS_JOINTS; j++) { joint_pos[j] = joints[j].pos_cmd; }
    if (kinematicsForwardOf(primary, joint_pos, &pos, &ff, &inv) == 0) {
        emcmotStatus->part_pos_cmd = pos;
    }
}

/* The tool frame in the work frame, transpose(work) * tool as
   toolFrameInWork() has it, at the commanded joints, for the status; and
   the machine axes in the work frame, transpose(work), for the machine
   jog frame on a type that turns the work. */
static void update_tool_frame(void)
{
    static int turns_type = -1, turns = 0;
    double joint_pos[EMCMOT_MAX_JOINTS] = {0,};
    PmRotationMatrix work, tool;
    const PmCartesian *w[3] = { &work.x, &work.y, &work.z };
    const PmCartesian *t[3] = { &tool.x, &tool.y, &tool.z };
    int j, a, b, f, primary;

    emcmotStatus->tool_frame_ok = 0;
    emcmotInternal->work_frame_ok = 0;
    emcmotInternal->tool_jog_ok = 0;
    if (!kinematicsToolFrame || !kinematicsWorkFrame) { return; }
    if (emcmotConfig->kinType == KINEMATICS_IDENTITY) { return; }
    for (j = 0; j < NO_OF_KINS_JOINTS; j++) { joint_pos[j] = joints[j].pos_cmd; }
    /* an identity type turns neither frame whatever the rotaries do, so it
       says nothing about where the tool points, and a machine frame type
       works in machine coordinates, where the machine jog runs along the
       slides however the table stands.  The primary type, the one that
       follows the part, still knows: a display under either shows the tool
       against the part as it has them, and a tool jog moves along the tool
       as the head stands, the move it makes under the primary type, as
       Fanuc's tool axis direction feed and Heidenhain's Manual Operation
       Tool Axis move without the tool centre point.  A type that is
       primary and machine both, a robot's flange, has its own frames. */
    if (switchkins_type >= 0 && switchkins_type < SWITCHKINS_MAX_TYPES) {
        f = emcmotStatus->switchkins_flags[switchkins_type];
        if (f >= 0 && ((f & KINSTYPE_IDENTITY)
                       || ((f & KINSTYPE_MACHINE) && !(f & KINSTYPE_PRIMARY)))) {
            primary = primary_kins_type();
            if (kinematicsToolFrameOf && kinematicsWorkFrameOf && primary >= 0
                && !(emcmotStatus->switchkins_flags[primary] & KINSTYPE_IDENTITY)) {
                if (kinematicsWorkFrameOf(primary, joint_pos, &work, &fflags) != 0
                    || kinematicsToolFrameOf(primary, joint_pos, &tool, &fflags) != 0) {
                    return;
                }
                for (a = 0; a < 3; a++) {
                    for (b = 0; b < 3; b++) {
                        emcmotStatus->tool_frame[3 * a + b] = w[a]->x * t[b]->x
                            + w[a]->y * t[b]->y + w[a]->z * t[b]->z;
                        /* entry (a, b) is component a of column b of the tool
                           frame, the machine's world being the machine frame */
                        emcmotInternal->tool_jog[3 * a + b] = frame_entry(t[b], a);
                    }
                }
                emcmotStatus->tool_frame_ok = 1;
                emcmotInternal->tool_jog_ok = 1;
                return;
            }
            /* with no other type to ask, a machine frame type's own frames
               are all there is */
            if (f & KINSTYPE_IDENTITY) { return; }
        }
    }
    if (kinematicsWorkFrame(joint_pos, &work, &fflags) != 0) { return; }
    if (turns_type != switchkins_type) {
        turns = work_frame_turns(joint_pos, &work);
        turns_type = switchkins_type;
    }
    if (turns) {
        /* entry (a, b) is component b of column a of the work frame */
        for (a = 0; a < 3; a++) {
            for (b = 0; b < 3; b++) {
                emcmotInternal->work_frame[3 * a + b] = frame_entry(w[a], b);
            }
        }
        emcmotInternal->work_frame_ok = 1;
    }
    if (kinematicsToolFrame(joint_pos, &tool, &fflags) != 0) { return; }
    /* entry (a, b) is column a of the work frame dotted with column b of
       the tool frame */
    for (a = 0; a < 3; a++) {
        for (b = 0; b < 3; b++) {
            emcmotStatus->tool_frame[3 * a + b] = w[a]->x * t[b]->x
                + w[a]->y * t[b]->y + w[a]->z * t[b]->z;
        }
    }
    emcmotStatus->tool_frame_ok = 1;
    for (a = 0; a < 9; a++) { emcmotInternal->tool_jog[a] = emcmotStatus->tool_frame[a]; }
    emcmotInternal->tool_jog_ok = 1;
}

/* The frame world jogs of X, Y and Z move along, for the teleop planners:
   the machine axes, which a type turning the work sees turned (the
   machine does not tilt when the table does); the tilted work plane, or
   the world axes where there is none; or the tool frame as the kinematics
   reports it, whatever plane is in effect, the world axes where there is
   none.  Every cycle, and when the frame or the plane changes. */
void emcmotUpdateJogFrame(void)
{
    double r[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    const double *m = emcmotInternal->work_frame;
    const double *p = emcmotInternal->work_plane;
    const double *t = emcmotInternal->tool_jog;
    int selected = (emcmotStatus->jog_frame != EMC_JOG_FRAME_MACHINE);
    int i;

    if (emcmotStatus->jog_frame == EMC_JOG_FRAME_MACHINE && emcmotInternal->work_frame_ok) {
        for (i = 0; i < 9; i++) { r[i] = m[i]; }
        selected = 1;
    } else if (emcmotStatus->jog_frame == EMC_JOG_FRAME_PLANE && emcmotInternal->work_plane_active) {
        for (i = 0; i < 9; i++) { r[i] = p[i]; }
    } else if (emcmotStatus->jog_frame == EMC_JOG_FRAME_TOOL && emcmotInternal->tool_jog_ok) {
        for (i = 0; i < 9; i++) { r[i] = t[i]; }
    }
    axis_set_jog_frame(selected, r);
}

static void update_status(void)
{
    int joint_num, axis_num, dio, aio, misc_error;
    emcmot_joint_t *joint;
    emcmot_joint_status_t *joint_status;
    emcmot_axis_status_t *axis_status;
#ifdef WATCH_FLAGS
    static int old_joint_flags[8];
    static int old_motion_flag;
#endif

    /* copy status info from private joint structure to status
       struct in shared memory */
    for (joint_num = 0; joint_num < ALL_JOINTS; joint_num++) {
	/* point to joint data */
	joint = &joints[joint_num];
	/* point to joint status */
	joint_status = &(emcmotStatus->joint_status[joint_num]);
	/* copy stuff */
#ifdef WATCH_FLAGS
	/*! \todo FIXME - this is for debugging */
	if ( old_joint_flags[joint_num] != joint->flag ) {
	    rtapi_print ( "Joint %d flag %04X -> %04X\n", joint_num, old_joint_flags[joint_num], joint->flag );
	    old_joint_flags[joint_num] = joint->flag;
	}
#endif
	joint_status->flag = joint->flag;
	joint_status->homing = get_homing(joint_num);
	joint_status->homed  = get_homed(joint_num);
	joint_status->pos_cmd = joint->pos_cmd;
	joint_status->pos_fb = joint->pos_fb;
	joint_status->vel_cmd = joint->vel_cmd;
	joint_status->acc_cmd = joint->acc_cmd;
	joint_status->ferror = joint->ferror;
	joint_status->ferror_high_mark = joint->ferror_high_mark;
	joint_status->backlash = joint->backlash;
	joint_status->max_pos_limit = joint->max_pos_limit;
	joint_status->min_pos_limit = joint->min_pos_limit;
	joint_status->min_ferror = joint->min_ferror;
	joint_status->max_ferror = joint->max_ferror;
    }
    if (get_allhomed()) {
        hal_set_bool(emcmot_hal_data->is_all_homed, 1);
    } else {
        hal_set_bool(emcmot_hal_data->is_all_homed, 0);
    }


    for (axis_num = 0; axis_num < EMCMOT_MAX_AXIS; axis_num++) {
        /* point to axis status */
        axis_status = &(emcmotStatus->axis_status[axis_num]);

        axis_status->teleop_vel_cmd = axis_get_teleop_vel_cmd(axis_num);
        axis_status->max_pos_limit = axis_get_max_pos_limit(axis_num);
        axis_status->min_pos_limit = axis_get_min_pos_limit(axis_num);
    }
    emcmotStatus->eoffset_pose.tran.x = axis_get_ext_offset_curr_pos(0);
    emcmotStatus->eoffset_pose.tran.y = axis_get_ext_offset_curr_pos(1);
    emcmotStatus->eoffset_pose.tran.z = axis_get_ext_offset_curr_pos(2);
    emcmotStatus->eoffset_pose.a      = axis_get_ext_offset_curr_pos(3);
    emcmotStatus->eoffset_pose.b      = axis_get_ext_offset_curr_pos(4);
    emcmotStatus->eoffset_pose.c      = axis_get_ext_offset_curr_pos(5);
    emcmotStatus->eoffset_pose.u      = axis_get_ext_offset_curr_pos(6);
    emcmotStatus->eoffset_pose.v      = axis_get_ext_offset_curr_pos(7);
    emcmotStatus->eoffset_pose.w      = axis_get_ext_offset_curr_pos(8);

    emcmotStatus->external_offsets_applied = hal_get_bool(emcmot_hal_data->eoffset_active);
    update_part_pos();
    update_tool_frame();
    emcmotUpdateJogFrame();

    for (dio = 0; dio < emcmotConfig->numDIO; dio++) {
	emcmotStatus->synch_di[dio] = hal_get_bool(emcmot_hal_data->synch_di[dio]);
	emcmotStatus->synch_do[dio] = hal_get_bool(emcmot_hal_data->synch_do[dio]);
    }

    for (aio = 0; aio < emcmotConfig->numAIO; aio++) {
	emcmotStatus->analog_input[aio] = hal_get_real(emcmot_hal_data->analog_input[aio]);
	emcmotStatus->analog_output[aio] = hal_get_real(emcmot_hal_data->analog_output[aio]);
    }

    for (misc_error=0; misc_error < emcmotConfig->numMiscError; misc_error++){
      emcmotStatus->misc_error[misc_error] = hal_get_bool(emcmot_hal_data->misc_error[misc_error]);
    }

    emcmotStatus->jogging_active = hal_get_bool(emcmot_hal_data->jog_is_active);
    if (get_homing_is_active() && !emcmotStatus->homing_active) {
        emcmotStatus->homing_runs++;
    }
    emcmotStatus->homing_active = get_homing_is_active();
    hal_set_bool(emcmot_hal_data->is_homing, emcmotStatus->homing_active);

    /*! \todo FIXME - the rest of this function is stuff that was apparently
       dropped in the initial move from emcmot.c to control.c.  I
       don't know how much is still needed, and how much is baggage.
    */

    /* motion emcmotInternal->coord_tp status */
    emcmotStatus->depth = tpQueueDepth(&emcmotInternal->coord_tp);
    emcmotStatus->activeDepth = tpActiveDepth(&emcmotInternal->coord_tp);
    emcmotStatus->id = tpGetExecId(&emcmotInternal->coord_tp);
    //KLUDGE add an API call for this
    emcmotStatus->reverse_run = emcmotInternal->coord_tp.reverse_run;
    emcmotStatus->tag = tpGetExecTag(&emcmotInternal->coord_tp);
    emcmotStatus->motionType = tpGetMotionType(&emcmotInternal->coord_tp);
    emcmotStatus->queueFull = tcqFull(&emcmotInternal->coord_tp.queue);

    /* check to see if we should pause in order to implement
       single emcmotStatus->stepping */

    if (emcmotStatus->stepping && emcmotInternal->idForStep != emcmotStatus->id) {
      tpPause(&emcmotInternal->coord_tp);
      emcmotStatus->stepping = 0;
      emcmotStatus->paused = 1;
    }
    // State Tags handling
    // Get the current executing trajectory component (the "Source of Truth")
    /* Update the HAL Output Pins from the active tag */
    // Line and Motion Type
    hal_set_sint(emcmot_hal_data->interp_line_number, emcmotStatus->tag.fields[GM_FIELD_LINE_NUMBER]);

    // Performance Metadata
    hal_set_real(emcmot_hal_data->interp_feedrate, emcmotStatus->tag.fields_float[GM_FIELD_FLOAT_FEED]);

    // Geometric Metadata
    hal_set_real(emcmot_hal_data->interp_arc_radius, emcmotStatus->tag.fields_float[GM_FIELD_FLOAT_ARC_RADIUS]);
    hal_set_real(emcmot_hal_data->interp_arc_center_x, emcmotStatus->tag.fields_float[GM_FIELD_FLOAT_ARC_CENTER_X]);
    hal_set_real(emcmot_hal_data->interp_arc_center_y, emcmotStatus->tag.fields_float[GM_FIELD_FLOAT_ARC_CENTER_Y]);
    hal_set_real(emcmot_hal_data->interp_arc_center_z, emcmotStatus->tag.fields_float[GM_FIELD_FLOAT_ARC_CENTER_Z]);

    // Get the current motion type from the tag (1=G1, 2=G2, 3=G3)
    int motion_type = (int)emcmotStatus->tag.fields[GM_FIELD_MOTION_MODE];
    if (motion_type == 10 || motion_type == 0) {
        /* --- G1/G0 STATIC HEADING --- */
        // For linear moves, the heading doesn't change during the segment.
        hal_set_real(emcmot_hal_data->interp_straight_heading, emcmotStatus->tag.fields_float[GM_FIELD_FLOAT_STRAIGHT_HEADING]);
    }
    else if (motion_type == 20 || motion_type == 30) {
        /* --- G2/G3: DYNAMIC ARC HEADING --- */

        // 1. Get Static Center from Tag
        double cx = emcmotStatus->tag.fields_float[GM_FIELD_FLOAT_ARC_CENTER_X];
        double cy = emcmotStatus->tag.fields_float[GM_FIELD_FLOAT_ARC_CENTER_Y];
        double cz = emcmotStatus->tag.fields_float[GM_FIELD_FLOAT_ARC_CENTER_Z];

        // 2. Get Real-Time Feedback Deltas
        double dx = emcmotStatus->carte_pos_fb.tran.x - cx;
        double dy = emcmotStatus->carte_pos_fb.tran.y - cy;
        double dz = emcmotStatus->carte_pos_fb.tran.z - cz;

        // 3. Determine Plane and Radial Angle
        int plane = emcmotStatus->tag.fields[GM_FIELD_PLANE];
        double angle_rad = 0.0; // Initialize to prevent "uninitialized" error

        if (plane == 170) {      // XY: X is Horizontal, Y is Verradiustical
            angle_rad = atan2(dy, dx);
        }
        else if (plane == 180) { // XZ: Z is Horizontal, X is Vertical
            angle_rad = atan2(dx, dz);
        }
        else if (plane == 190) { // YZ: Y is Horizontal, Z is Vertical
            angle_rad = atan2(dz, dy);
        }
        // Optional: add an else here for a default plane if 170/180/190 aren't found

        // 4. Calculate Normal Heading (Tool-to-Center)
        double normal_deg = (angle_rad * (180.0 / M_PI)) + 180.0;
        while (normal_deg < 0) normal_deg += 360.0;
        while (normal_deg >= 360.0) normal_deg -= 360.0;
        hal_set_real(emcmot_hal_data->interp_normal_heading, normal_deg);

        // 5. Calculate Tangent Heading (Direction of Travel)
        double tangent_rad = (motion_type == 30) ? (angle_rad + (M_PI / 2.0)) : (angle_rad - (M_PI / 2.0));
        double heading_deg = tangent_rad * (180.0 / M_PI);

        // 6. Final Normalization and Assignment
        while (heading_deg < 0) heading_deg += 360.0;
        while (heading_deg >= 360.0) heading_deg -= 360.0;

        if (emcmot_hal_data->interp_straight_heading) {
        hal_set_real(emcmot_hal_data->interp_straight_heading, heading_deg);
        }
    }
#ifdef WATCH_FLAGS
    /*! \todo FIXME - this is for debugging */
    if ( old_motion_flag != emcmotStatus->motionFlag ) {
	rtapi_print ( "Motion flag %04X -> %04X\n", old_motion_flag, emcmotStatus->motionFlag );
	old_motion_flag = emcmotStatus->motionFlag;
    }
#endif
}
