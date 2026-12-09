/********************************************************************
* Description: tc.h
*   Discriminate-based trajectory planning
*
*   Derived from a work by Fred Proctor & Will Shackleford
*
* Author:
* License: GPL Version 2
* System: Linux
*    
* Copyright (c) 2004 All rights reserved.
********************************************************************/
#ifndef TC_TYPES_H
#define TC_TYPES_H

#include <posemath.h>
#include <emcpos.h>
#include <emcmotcfg.h>

#include "spherical_arc.h"
#include <nml_intf/state_tag.h>

#define BLEND_DIST_FRACTION 0.5
/* values for endFlag */
typedef enum {
    TC_TERM_COND_STOP = 0,
    TC_TERM_COND_EXACT = 1,
    TC_TERM_COND_PARABOLIC = 2,
    TC_TERM_COND_TANGENT = 3
} tc_term_cond_t;

typedef enum {
    TC_LINEAR = 1,
    TC_CIRCULAR = 2,
    TC_RIGIDTAP = 3,
    TC_SPHERICAL = 4,
    TC_JOINT = 5
} tc_motion_type_t;

typedef enum {
    TC_SYNC_NONE = 0,
    TC_SYNC_VELOCITY,
    TC_SYNC_POSITION
} tc_spindle_sync_t;

typedef enum {
    TC_DIR_FORWARD = 0,
    TC_DIR_REVERSE
} tc_direction_t;

#define TC_GET_PROGRESS 0
#define TC_GET_STARTPOINT 1
#define TC_GET_ENDPOINT 2

#define TC_OPTIM_UNTOUCHED 0
#define TC_OPTIM_AT_MAX 1

#define TC_ACCEL_TRAPZ 0
#define TC_ACCEL_RAMP 1

/**
 * Spiral arc length approximation by quadratic fit.
 */
typedef struct {
    double b0;                  /* 2nd order coefficient */
    double b1;                  /* 1st order coefficient */
    double total_planar_length; /* total arc length in plane */
    int spiral_in;              /* flag indicating spiral is inward,
                                   rather than outward */
} SpiralArcLengthFit;


/* structure for individual trajectory elements */

typedef struct {
    PmCartLine xyz;
    PmCartLine abc;
    PmCartLine uvw;
} PmLine9;

typedef struct {
    PmCircle xyz;
    PmCartLine abc;
    PmCartLine uvw;
    SpiralArcLengthFit fit;
} PmCircle9;

typedef struct {
    SphericalArc xyz;
    PmCartesian abc;
    PmCartesian uvw;
} Arc9;

typedef enum {
    RIGIDTAP_START,
    TAPPING, REVERSING, RETRACTION, FINAL_REVERSAL, FINAL_PLACEMENT
} RIGIDTAP_STATE;

typedef unsigned long long iomask_t; // 64 bits on both x86 and x86_64

typedef struct {
    char anychanged;
    iomask_t dio_mask;
    iomask_t aio_mask;
    signed char dios[EMCMOT_MAX_DIO];
    double aios[EMCMOT_MAX_AIO];
} syncdio_t;

typedef struct {
    PmCartLine xyz;             // original, but elongated, move down
    PmCartLine aux_xyz;         // this will be generated on the fly, for the other
                            // two moves: retraction, final placement
    PmCartesian abc;
    PmCartesian uvw;
    double reversal_target;
    double reversal_scale;
    double spindlerevs_at_reversal;
    RIGIDTAP_STATE state;
} PmRigidTap;

/* A segment interpolated in joint space: every joint runs from start to
 * end together, the longest one setting the pace.  The world poses at the
 * two ends are what the segments around it see; the position along the way
 * is not a line in world space and the servo thread reports it from the
 * forward kinematics.
 *
 * Or, where path_type is a kinematics type, a line on that type while
 * another is in force: the pose runs straight from path_start to path_end
 * as that type has them, the progress measured as canon measured it, and
 * the servo thread solves the joints with that type's inverse every cycle
 * and writes them back to now.  start and end are still the ends, exact. */
typedef struct {
    double start[EMCMOT_MAX_JOINTS];
    double end[EMCMOT_MAX_JOINTS];
    int num_joints;
    EmcPose world_start;
    EmcPose world_end;
    int path_type;
    EmcPose path_start;
    EmcPose path_end;
    double now[EMCMOT_MAX_JOINTS];
    int now_valid;
    double seconds;     // the time a feed asked for, 0 for none
} PmJointLine;

typedef struct {
    double cycle_time;
    //Position stuff
    double target;          // actual segment length
    double progress;        // where are we in the segment?  0..target
    double nominal_length;
    // a line run by the angle of a swing beside a pole: along it the
    // fraction is tan of an angle that goes evenly from warp_from to
    // warp_to with progress, and target is the line's length times
    // warp_stretch; 0 for a line run evenly
    double warp_from, warp_to, warp_stretch;
    // a line steered through a pole: the steer_n joints in steer_joint go
    // straight from steer_from to steer_to with the fraction, the tool
    // points where the kinematics has them point it and the tip stays on
    // the line; 0 for a line run on its pose
    int steer_n;
    int steer_joint[EMCMOT_STEER_JOINTS];
    double steer_from[EMCMOT_STEER_JOINTS], steer_to[EMCMOT_STEER_JOINTS];

    //Velocity
    double reqvel;          // vel requested by F word, calc'd by task
    double target_vel;      // velocity to actually track, limited by other factors
    double maxvel;          // max possible vel (feed override stops here)
    double vlimit_scale;    // vLimit scale for this move, 0 no limit
    double currentvel;      // keep track of current step (vel * cycle_time)
    double last_move_length;// last move length
    double finalvel;        // velocity to aim for at end of segment
    double term_vel;        // actual velocity at termination of segment
    double kink_vel;        // Temporary way to store our calculation of maximum velocity we can handle if this segment is declared tangent with the next
    double kink_accel_reduce_prev; // How much to reduce the allowed tangential acceleration to account for the extra acceleration at an approximate tangent intersection.
    double kink_accel_reduce; // How much to reduce the allowed tangential acceleration to account for the extra acceleration at an approximate tangent intersection.

    double factor;

    double targetvel;
    double vt;

    //Jerk
    double maxjerk;                // max jerk for S-curve motion
    double blend_maxjerk;          // max jerk during blend (set by look-ahead)
    double currentjerk;            // current jerk for S-curve planning
    double currentacc;             // current acceleration for S-curve planning
    double lastacc;

    //Acceleration
    double maxaccel;        // accel calc'd by task
    double acc_ratio_tan;// ratio between normal and tangential accel

    int id;                 // segment's serial number
    struct state_tag_t tag; // state tag corresponding to running motion

    union {                 // describes the segment's start and end positions
        PmLine9 line;
        PmCircle9 circle;
        PmRigidTap rigidtap;
        Arc9 arc;
        PmJointLine joint;
    } coords;

    int motion_type;       // TC_LINEAR (coords.line) or
                            // TC_CIRCULAR (coords.circle) or
                            // TC_RIGIDTAP (coords.rigidtap) or
                            // TC_JOINT (coords.joint)
    int active;            // this motion is being executed
    int canon_motion_type;  // this motion is due to which canon function?
    int term_cond;          // gcode requests continuous feed at the end of
                            // this segment (g64 mode)

    int blending_next;      // segment is being blended into following segment
    double blend_vel;       // velocity below which we should start blending
    double tolerance;       // during the blend at the end of this move,
                            // stay within this distance from the path.
    int synchronized;       // spindle sync state
    double uu_per_rev;      // for sync, user units per rev (e.g. 0.0625 for 16tpi)
    double angle_offset;    // spindle angle offset from index (revolutions) for D word
    double vel_at_blend_start;
    int sync_accel;         // we're accelerating up to sync with the spindle
    unsigned char enables;  // Feed scale, etc, enable bits for this move
    int atspeed;           // wait for the spindle to be at-speed before starting this move
    syncdio_t syncdio;      // synched DIO's for this move. what to turn on/off
    int indexer_jnum;  // which joint to unlock (for a locking indexer) to make this move, -1 for none
    int optimization_state;             // At peak velocity during blends)
    int on_final_decel;
    int blend_prev;
    int accel_mode;
    int splitting;          // the segment is less than 1 cycle time
                            // away from the end.
    int split_scurve;       // the cycle that found the split ran S-curve
    int remove;             // Flag to remove the segment from the queue
    int active_depth;       /* Active depth (i.e. how many segments
                            * after this will it take to slow to zero
                            * speed) */
    int finalized;

    // Temporary status flags (reset each cycle)
    int is_blending;

    // Ruckig trajectory planner support
    void *ruckig_planner;              // Ruckig planner handle (opaque pointer)
    double ruckig_trajectory_time;     // current trajectory time (seconds from trajectory start)
    int ruckig_planned;                // whether Ruckig planning completed (1=planned, 0=not)
    // Store last planning parameters for detecting parameter changes
    double ruckig_last_maxaccel;       // max acceleration used in last planning
    double ruckig_last_maxjerk;        // max jerk used in last planning
    double ruckig_last_target_vel;     // target velocity used in last planning
    double ruckig_last_final_vel;      // final velocity used in last planning
    double ruckig_last_target_pos;     // target position used in last planning
    int ruckig_last_use_velocity_control;  // control mode used in last planning (1=velocity, 0=position)
    double ruckig_last_req_pos;        // last req_pos value from Ruckig (for velocity control incremental calc)
    double ruckig_last_feed_override;  // feed override value at last planning (for debug and change detection)
    // One flag per Ruckig plan-failure site in tpCalculateSCurveAccel. Set
    // once a failure of that kind has been logged for this segment, so a
    // segment Ruckig can never solve logs ONCE per failure site instead of
    // every servo cycle (1kHz) -> avoids a multi-GB log flood on long soak
    // runs. Cleared by tcInit on every new segment.
    int ruckig_fail_logged_pool;        // pool acquire returned NULL
    int ruckig_fail_logged_vel_replan;  // velocity control, replan failed
    int ruckig_fail_logged_vel_first;   // velocity control, first attempt failed
    int ruckig_fail_logged_pos_replan;  // position control, replan failed
    int ruckig_fail_logged_pos_first;   // position control, first attempt failed
} TC_STRUCT;

#endif				/* TC_TYPES_H */
