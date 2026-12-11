/********************************************************************
* Description: emccanon.cc
*   Canonical definitions for 3-axis NC application
*
*   Derived from a work by Fred Proctor & Will Shackleford
*
* Author:
* License: GPL Version 2
* System: Linux
*    
* Copyright (c) 2004 All rights reserved.
********************************************************************/
/*

  Notes:

  Units
  -----
  Values are stored internally as mm and degree units, e.g, program
  offsets, end point, tool length offset.  These are "internal
  units". "External units" are the units used by the EMC motion planner.
  All lengths and units output by the interpreter are converted to
  internal units here, using FROM_PROG_LEN,ANG, and then
  TO_EXT_LEN(),ANG are called to convert these to external units.

  Tool Length Offsets
  -------------------
  The interpreter does not subtract off tool length offsets. It calls
  USE_TOOL_LENGTH_OFFSETS(length), which we record here and apply to
  all appropriate values subsequently.

  NURBS
  -----
  The code in this file for nurbs calculations is from University of Palermo.
  The publications can be found at: http://wiki.linuxcnc.org/cgi-bin/wiki.pl?NURBS
  AMST08_art837759.pdf and ECME14.pdf

  1: 
  M. Leto, R. Licari, E. Lo Valvo1 , M. Piacentini:
  CAD/CAM INTEGRATION FOR NURBS PATH INTERPOLATION ON PC BASED REAL-TIME NUMERICAL CONTROL
  Proceedings of AMST 2008 Conference, 2008, pp. 223-233

  2:
  ERNESTO LO VALVO, STEFANO DRAGO:
  An Efficient NURBS Path Generator for a Open Source CNC
  Recent Advances in Mechanical Engineering (pp.173-180). WSEAS Press

  The code from University of Palermo is modified to work on planes xy, yz and zx by Joachim Franek
  */

#include "logutil.hh"
#include <stdio.h>
#include <stdarg.h>
#include <math.h>
#include <string.h>		// strncpy()
#include <fstream>
#include <iostream>
#include <sstream>
#include <vector>
#include <ctype.h>		// isspace()
#include <nml_intf/emc.hh>		// EMC NML
#include <nml_intf/emc_nml.hh>
#include <kinematics.h>		// SWITCHKINS_MAX_TYPES
#include <nml_intf/canon.hh>
#include <nml_intf/nurbs_math.hh>
#include <nml_intf/canon_position.hh>		// data type for a machine position
#include "nml_intf/interpl_nml.hh"		// interp_list
#include <nml_intf/emcglb.h>		// TRAJ_MAX_VELOCITY
#include <nml_intf/modal_state.hh>
#include "tooldata/tooldata.hh"
#include "taskclass.hh"
#include <axis_kinds.hh>
#include <algorithm>
#include <unistd.h>		// getpid()
#include <hal.h>
#include <inifile.hh>
#include <kinematics_user.h>
#include <motion_planning/segment_cap.hh>

using namespace linuxcnc;

//#define EMCCANON_DEBUG

//Simple compile-time debug macro
#ifdef EMCCANON_DEBUG
#define canon_debug(...) printf(__VA_ARGS__)
#else
#define canon_debug(...)
#endif

/*
  Origin offsets, length units, and active plane are all maintained
  here in this file. Controller runs in absolute mode, and does not
  have plane select concept.

  programOrigin is stored in mm always, and converted when set or read.
  When it's applied to positions, convert positions to mm units first
  and then add programOrigin.

  Units are then converted from mm to external units, as reported by
  the GET_EXTERNAL_LENGTH_UNITS() function.
  */

static CanonConfig_t canon;

static int debug_velacc = 0;

static StateTag _tag;

void UPDATE_TAG(const StateTag& tag) {
    canon_debug("--Got UPDATE_TAG: %ld--\n", (long)tag.fields[GM_FIELD_LINE_NUMBER]);
    _tag = tag;
}

/* macros for converting internal (mm/deg) units to external units */
#define TO_EXT_LEN(mm) ((mm) * GET_EXTERNAL_LENGTH_UNITS())
#define TO_EXT_ANG(deg) ((deg) * GET_EXTERNAL_ANGLE_UNITS())

/* macros for converting external units to internal (mm/deg) units */
#define FROM_EXT_LEN(ext) ((ext) / GET_EXTERNAL_LENGTH_UNITS())
#define FROM_EXT_ANG(ext) ((ext) / GET_EXTERNAL_ANGLE_UNITS())

/* macros for converting internal (mm/deg) units to program units */
#define TO_PROG_LEN(mm) ((mm) / (canon.lengthUnits == CANON_UNITS_INCHES ? 25.4 : canon.lengthUnits == CANON_UNITS_CM ? 10.0 : 1.0))
#define TO_PROG_ANG(deg) (deg)

/* macros for converting program units to internal (mm/deg) units */
#define FROM_PROG_LEN(prog) ((prog) * (canon.lengthUnits == CANON_UNITS_INCHES ? 25.4 : canon.lengthUnits == CANON_UNITS_CM ? 10.0 : 1.0))
#define FROM_PROG_ANG(prog) (prog)

/* [AXIS_<letter>] TYPE and [TRAJ] FEED_AXES */
static AxisKinds kinds = axisKindsDefault();

#define AXIS_ANG(n) axisKindsAngular(kinds, (n))
#define TO_EXT_AX(n, v) (AXIS_ANG(n) ? TO_EXT_ANG(v) : TO_EXT_LEN(v))
#define FROM_EXT_AX(n, v) (AXIS_ANG(n) ? FROM_EXT_ANG(v) : FROM_EXT_LEN(v))
#define TO_PROG_AX(n, v) (AXIS_ANG(n) ? TO_PROG_ANG(v) : TO_PROG_LEN(v))
#define FROM_PROG_AX(n, v) (AXIS_ANG(n) ? FROM_PROG_ANG(v) : FROM_PROG_LEN(v))

/* Certain axes are periodic.  Hardcode this for now */
#define IS_PERIODIC(axisnum) \
    ((axisnum) == 3 || (axisnum) == 4 || (axisnum) == 5)

// this doesn't quite work yet: disable
#undef IS_PERIODIC
#define IS_PERIODIC(axisnum) (0)

#define AXIS_PERIOD(axisnum) (IS_PERIODIC(axisnum) ? 360 : 0)

//KLUDGE kinematic data struct (instead of returning a single float value)
//FIXME This should really be refactored into a more general structure, but this
//means tearing up the getStraightXXX functions, which probably means
//converting to canon_position operators
struct VelData {
    double tmax;
    double vel;
    double dtot;
};

struct AccelData{
    double tmax;
    double acc;
    double dtot;
};

struct JerkData{
    double tmax;
    double jerk;
    double dtot;
};

static PM_QUATERNION quat(1, 0, 0, 0);

static void flush_segments(void);


/**
 * Add the the given line number and append the message to the interp list.
 * Note that the append function takes the message by reference, so this also
 * needs to have the message passed in by reference or it barfs.
 */
static inline void tag_and_send(std::unique_ptr<EMC_TRAJ_CMD_MSG> &&msg, StateTag const &tag) {
    msg->tag = tag;
    interp_list.append(std::move(msg));
}

/*
  These decls were from the old 3-axis canon.hh, and refer functions
  defined here that are used for convenience but no longer have decls
  in the 6-axis canon.hh. So, we declare them here now.
*/

#ifndef D2R
#define D2R(r) ((r)*M_PI/180.0)
#endif

static void rotate(double &x, double &y, double theta) {
    double xx, yy;
    double t = D2R(theta);
    xx = x;
    yy = y;
    x = xx * cos(t) - yy * sin(t); 
    y = xx * sin(t) + yy * cos(t);
}


// The tilted work plane, the innermost stage of the chain: what a program
// calls X Y Z is R * xyz + O in the coordinate system that was active when
// the plane was defined.  Rotary and UVW words do not pass through it.
static void g68_apply(double &x, double &y, double &z) {
    if (!canon.g68Active) { return; }
    const double *r = canon.g68Rotation;
    double px = x, py = y, pz = z;
    x = r[0]*px + r[1]*py + r[2]*pz + canon.g68Offset[0];
    y = r[3]*px + r[4]*py + r[5]*pz + canon.g68Offset[1];
    z = r[6]*px + r[7]*py + r[8]*pz + canon.g68Offset[2];
}

static void g68_remove(double &x, double &y, double &z) {
    if (!canon.g68Active) { return; }
    const double *r = canon.g68Rotation;
    double px = x - canon.g68Offset[0];
    double py = y - canon.g68Offset[1];
    double pz = z - canon.g68Offset[2];
    x = r[0]*px + r[3]*py + r[6]*pz;
    y = r[1]*px + r[4]*py + r[7]*pz;
    z = r[2]*px + r[5]*py + r[8]*pz;
}

// a direction: the rotation of the plane without its origin
static void g68_rotate(double &x, double &y, double &z) {
    if (!canon.g68Active) { return; }
    const double *r = canon.g68Rotation;
    double px = x, py = y, pz = z;
    x = r[0]*px + r[1]*py + r[2]*pz;
    y = r[3]*px + r[4]*py + r[5]*pz;
    z = r[6]*px + r[7]*py + r[8]*pz;
}

// The rotation of the coordinate system: about Z alone as it always was,
// or the matrix where it is also turned about X or Y.
static bool g5x_tilted() {
    return canon.yz_rotation != 0.0 || canon.zx_rotation != 0.0;
}

static void g5x_rotate(double &x, double &y, double &z) {
    if (!g5x_tilted()) {
        rotate(x, y, canon.xy_rotation);
        return;
    }
    const double *r = canon.g5xRotation;
    double px = x, py = y, pz = z;
    x = r[0]*px + r[1]*py + r[2]*pz;
    y = r[3]*px + r[4]*py + r[5]*pz;
    z = r[6]*px + r[7]*py + r[8]*pz;
}

static void g5x_unrotate(double &x, double &y, double &z) {
    if (!g5x_tilted()) {
        rotate(x, y, -canon.xy_rotation);
        return;
    }
    const double *r = canon.g5xRotation;
    double px = x, py = y, pz = z;
    x = r[0]*px + r[3]*py + r[6]*pz;
    y = r[1]*px + r[4]*py + r[7]*pz;
    z = r[2]*px + r[5]*py + r[8]*pz;
}

/**
 * Rotation of a direction vector into the world frame: the tilted work
 * plane first, then the rotation of the coordinate system.
 */
static void to_rotated(PM_CARTESIAN &vec) {
    g68_rotate(vec.x, vec.y, vec.z);
    g5x_rotate(vec.x, vec.y, vec.z);
}
#if 0
static void from_rotated(PM_CARTESIAN &vec) {
    rotate(vec.x,vec.y,-canon.xy_rotation);
}
#endif
static void rotate_and_offset(CANON_POSITION & pos) {

    g68_apply(pos.x, pos.y, pos.z);

    pos += canon.g92Offset;

    g5x_rotate(pos.x, pos.y, pos.z);

    pos += canon.g5xOffset;

    pos += canon.toolOffset;
}

static void rotate_and_offset_xyz(PM_CARTESIAN & xyz) {

    g68_apply(xyz.x, xyz.y, xyz.z);

    xyz += canon.g92Offset.xyz();

    g5x_rotate(xyz.x, xyz.y, xyz.z);

    xyz += canon.g5xOffset.xyz();

    xyz += PM_CARTESIAN(canon.toolOffset.tran.x,
			canon.toolOffset.tran.y,
			canon.toolOffset.tran.z);
}

static CANON_POSITION unoffset_and_unrotate_pos(const CANON_POSITION& pos) {
    CANON_POSITION res;

    res = pos;

    res -= canon.toolOffset;
    
    res -= canon.g5xOffset;

    g5x_unrotate(res.x, res.y, res.z);

    res -= canon.g92Offset;

    g68_remove(res.x, res.y, res.z);

    return res;
}

static void rotate_and_offset_pos(double &x, double &y, double &z, double &a, double &b, double &c, double &u, double &v, double &w) {
    g68_apply(x, y, z);

    x += canon.g92Offset.x;
    y += canon.g92Offset.y;
    z += canon.g92Offset.z;
    a += canon.g92Offset.a;
    b += canon.g92Offset.b;
    c += canon.g92Offset.c;
    u += canon.g92Offset.u;
    v += canon.g92Offset.v;
    w += canon.g92Offset.w;

    g5x_rotate(x, y, z);

    x += canon.g5xOffset.x;
    y += canon.g5xOffset.y;
    z += canon.g5xOffset.z;
    a += canon.g5xOffset.a;
    b += canon.g5xOffset.b;
    c += canon.g5xOffset.c;
    u += canon.g5xOffset.u;
    v += canon.g5xOffset.v;
    w += canon.g5xOffset.w;

    x += canon.toolOffset.tran.x;
    y += canon.toolOffset.tran.y;
    z += canon.toolOffset.tran.z;
    a += canon.toolOffset.a;
    b += canon.toolOffset.b;
    c += canon.toolOffset.c;
    u += canon.toolOffset.u;
    v += canon.toolOffset.v;
    w += canon.toolOffset.w;
}


static CANON_POSITION unoffset_and_unrotate_pos(const EmcPose& pos) {
    CANON_POSITION res(pos);
    return unoffset_and_unrotate_pos(res);
}

static void from_prog(double &x, double &y, double &z, double &a, double &b, double &c, double &u, double &v, double &w) {
    x = FROM_PROG_LEN(x);
    y = FROM_PROG_LEN(y);
    z = FROM_PROG_LEN(z);
    a = FROM_PROG_AX(AXIS_A, a);
    b = FROM_PROG_AX(AXIS_B, b);
    c = FROM_PROG_AX(AXIS_C, c);
    u = FROM_PROG_AX(AXIS_U, u);
    v = FROM_PROG_AX(AXIS_V, v);
    w = FROM_PROG_AX(AXIS_W, w);
}

static void from_prog(CANON_POSITION &pos) {
    pos.x = FROM_PROG_LEN(pos.x);
    pos.y = FROM_PROG_LEN(pos.y);
    pos.z = FROM_PROG_LEN(pos.z);
    pos.a = FROM_PROG_AX(AXIS_A, pos.a);
    pos.b = FROM_PROG_AX(AXIS_B, pos.b);
    pos.c = FROM_PROG_AX(AXIS_C, pos.c);
    pos.u = FROM_PROG_AX(AXIS_U, pos.u);
    pos.v = FROM_PROG_AX(AXIS_V, pos.v);
    pos.w = FROM_PROG_AX(AXIS_W, pos.w);
}

static void from_prog_len(PM_CARTESIAN &vec) {
    vec.x = FROM_PROG_LEN(vec.x);
    vec.y = FROM_PROG_LEN(vec.y);
    vec.z = FROM_PROG_LEN(vec.z);
}
#if 0
static void to_ext(double &x, double &y, double &z, double &a, double &b, double &c, double &u, double &v, double &w) {
    x = TO_EXT_LEN(x);
    y = TO_EXT_LEN(y);
    z = TO_EXT_LEN(z);
    a = TO_EXT_AX(AXIS_A, a);
    b = TO_EXT_AX(AXIS_B, b);
    c = TO_EXT_AX(AXIS_C, c);
    u = TO_EXT_AX(AXIS_U, u);
    v = TO_EXT_AX(AXIS_V, v);
    w = TO_EXT_AX(AXIS_W, w);
}

static void to_ext(CANON_POSITION & pos) {
    pos.x=TO_EXT_LEN(pos.x);
    pos.y=TO_EXT_LEN(pos.y);
    pos.z=TO_EXT_LEN(pos.z);
    pos.a=TO_EXT_AX(AXIS_A, pos.a);
    pos.b=TO_EXT_AX(AXIS_B, pos.b);
    pos.c=TO_EXT_AX(AXIS_C, pos.c);
    pos.u=TO_EXT_AX(AXIS_U, pos.u);
    pos.v=TO_EXT_AX(AXIS_V, pos.v);
    pos.w=TO_EXT_AX(AXIS_W, pos.w);
}
#endif

static PM_CARTESIAN to_ext_len(const PM_CARTESIAN & pos) {
    PM_CARTESIAN ret;
    ret.x = TO_EXT_LEN(pos.x);
    ret.y = TO_EXT_LEN(pos.y);
    ret.z = TO_EXT_LEN(pos.z);
    return ret;
}

static EmcPose to_ext_pose(double x, double y, double z, double a, double b, double c, double u, double v, double w) {
    EmcPose result;
    result.tran.x = TO_EXT_LEN(x);
    result.tran.y = TO_EXT_LEN(y);
    result.tran.z = TO_EXT_LEN(z);
    result.a = TO_EXT_AX(AXIS_A, a);
    result.b = TO_EXT_AX(AXIS_B, b);
    result.c = TO_EXT_AX(AXIS_C, c);
    result.u = TO_EXT_AX(AXIS_U, u);
    result.v = TO_EXT_AX(AXIS_V, v);
    result.w = TO_EXT_AX(AXIS_W, w);
    return result;
}

static EmcPose to_ext_pose(const CANON_POSITION & pos) {
    EmcPose result;
    result.tran.x = TO_EXT_LEN(pos.x);
    result.tran.y = TO_EXT_LEN(pos.y);
    result.tran.z = TO_EXT_LEN(pos.z);
    result.a = TO_EXT_AX(AXIS_A, pos.a);
    result.b = TO_EXT_AX(AXIS_B, pos.b);
    result.c = TO_EXT_AX(AXIS_C, pos.c);
    result.u = TO_EXT_AX(AXIS_U, pos.u);
    result.v = TO_EXT_AX(AXIS_V, pos.v);
    result.w = TO_EXT_AX(AXIS_W, pos.w);
    return result;
}

static void to_prog(CANON_POSITION &e) {
    e.x = TO_PROG_LEN(e.x);
    e.y = TO_PROG_LEN(e.y);
    e.z = TO_PROG_LEN(e.z);
    e.a = TO_PROG_AX(AXIS_A, e.a);
    e.b = TO_PROG_AX(AXIS_B, e.b);
    e.c = TO_PROG_AX(AXIS_C, e.c);
    e.u = TO_PROG_AX(AXIS_U, e.u);
    e.v = TO_PROG_AX(AXIS_V, e.v);
    e.w = TO_PROG_AX(AXIS_W, e.w);
}

static int axis_valid(int n) {
    return emcStatus->motion.traj.axis_mask & (1<<n);
}

static void canonUpdateEndPoint(double x, double y, double z, 
                                double a, double b, double c,
                                double u, double v, double w)
{
    canon.endPoint.x = x;
    canon.endPoint.y = y;
    canon.endPoint.z = z;

    canon.endPoint.a = a;
    canon.endPoint.b = b;
    canon.endPoint.c = c;

    canon.endPoint.u = u;
    canon.endPoint.v = v;
    canon.endPoint.w = w;
}

static void canonUpdateEndPoint(const CANON_POSITION & pos)
{
    canon.endPoint = pos;
}

/* External call to update the canon end point.
   Called by emctask during skipping of lines (run-from-line) */
void CANON_UPDATE_END_POINT(double x, double y, double z, 
			    double a, double b, double c, 
			    double u, double v, double w)
{
    canonUpdateEndPoint(FROM_PROG_LEN(x),FROM_PROG_LEN(y),FROM_PROG_LEN(z),
			FROM_PROG_AX(AXIS_A, a),FROM_PROG_AX(AXIS_B, b),FROM_PROG_AX(AXIS_C, c),
			FROM_PROG_AX(AXIS_U, u),FROM_PROG_AX(AXIS_V, v),FROM_PROG_AX(AXIS_W, w));
}

static double toExtVel(double vel) {
    if (canon.cartesian_move && !canon.angular_move) {
	return TO_EXT_LEN(vel);
    } else if (!canon.cartesian_move && canon.angular_move) {
	return TO_EXT_ANG(vel);
    } else if (canon.cartesian_move && canon.angular_move) {
	return TO_EXT_LEN(vel);
    } else { //seems this case was forgotten, neither linear, neither angular move (we are only sending vel)
	return TO_EXT_LEN(vel);
    }	
}

static double toExtAcc(double acc) { return toExtVel(acc); }

static double fromExtVel(double vel) {
    if (!canon.cartesian_move && canon.angular_move) {
        return FROM_EXT_ANG(vel);
    }
    return FROM_EXT_LEN(vel);
}

static void send_g5x_msg(int index) {
    flush_segments();

    /* append it to interp list so it gets updated at the right time, not at
       read-ahead time */
    auto set_g5x_msg = std::make_unique<EMC_TRAJ_SET_G5X>();

    set_g5x_msg->g5x_index = index;

    set_g5x_msg->origin = to_ext_pose(canon.g5xOffset);

    for (int s = 0; s < emcStatus->motion.traj.spindles; s++){
        if(canon.spindle[s].css_maximum) {
            SET_SPINDLE_SPEED(s, canon.spindle[s].speed);
        }
    }
    interp_list.append(std::move(set_g5x_msg));
}

static void send_g92_msg(void) {
    flush_segments();

    /* append it to interp list so it gets updated at the right time, not at
       read-ahead time */
    auto set_g92_msg = std::make_unique<EMC_TRAJ_SET_G92>();

    set_g92_msg->origin = to_ext_pose(canon.g92Offset);

    for (int s = 0; s < emcStatus->motion.traj.spindles; s++){
        if(canon.spindle[s].css_maximum) {
            SET_SPINDLE_SPEED(s, canon.spindle[s].speed);
        }
    }
    interp_list.append(std::move(set_g92_msg));
}

// Status has the three angles; canon the matrix they make,
// Rz(xy) * Ry(zx) * Rx(yz).
static void send_rotation() {
    double a = D2R(canon.yz_rotation), b = D2R(canon.zx_rotation), c = D2R(canon.xy_rotation);
    double ca = cos(a), sa = sin(a), cb = cos(b), sb = sin(b), cc = cos(c), sc = sin(c);
    double *r = canon.g5xRotation;

    r[0] = cc*cb; r[1] = cc*sb*sa - sc*ca; r[2] = cc*sb*ca + sc*sa;
    r[3] = sc*cb; r[4] = sc*sb*sa + cc*ca; r[5] = sc*sb*ca - cc*sa;
    r[6] = -sb;   r[7] = cb*sa;            r[8] = cb*ca;

    auto sr = std::make_unique<EMC_TRAJ_SET_ROTATION>();
    sr->rotation = canon.xy_rotation;
    sr->rotation_yz = canon.yz_rotation;
    sr->rotation_zx = canon.zx_rotation;
    interp_list.append(std::move(sr));
}

void SET_XY_ROTATION(double t) {
    canon.xy_rotation = t;
    send_rotation();
}

void SET_YZ_ZX_ROTATION(double yz, double zx) {
    flush_segments();
    canon.yz_rotation = yz;
    canon.zx_rotation = zx;
    send_rotation();
}


void HOME_CYCLE(void)
{
    // STRAIGHT_FEED/STRAIGHT_TRAVERSE buffer points into chained_points for
    // arc-blend lookahead and only append to interp_list on flush (see
    // see_segment()/flush_segments()). Without flushing here first, any
    // motion queued just before this G28.2 would get silently reordered to
    // execute AFTER the home instead of before it.
    flush_segments();
    auto msg = std::make_unique<EMC_JOINT_HOME>();
    msg->joint = -1;   // -1 = all joints (HOME_SEQUENCE order)
    interp_list.append(std::move(msg));
}

/* G28.2 Pn -- home a single joint. joint is the interp's already-validated
 * (non-negative) P value; task range-checks it against the machine's
 * configured joint count in emcJointHome() (taskintf.cc). */
void HOME_CYCLE_JOINT(int joint)
{
    flush_segments(); // see HOME_CYCLE
    auto msg = std::make_unique<EMC_JOINT_HOME>();
    msg->joint = joint;
    interp_list.append(std::move(msg));
}

void SET_G68_FRAME(double x, double y, double z,
                   const double rotation[9], int active,
                   const double defined_origin[3],
                   const double defined_rotation[9],
                   const double kins_shift[3],
                   const double kins_rotation[9])
{
    flush_segments();

    canon.g68Offset[0] = FROM_PROG_LEN(x);
    canon.g68Offset[1] = FROM_PROG_LEN(y);
    canon.g68Offset[2] = FROM_PROG_LEN(z);
    for (int i = 0; i < 9; i++) { canon.g68Rotation[i] = rotation[i]; }
    canon.g68Active = active;

    // status has the plane as defined and the second feature coordinate
    // system apart, as the standard controls report them
    auto msg = std::make_unique<EMC_TRAJ_SET_G68>();
    msg->origin.tran.x = TO_EXT_LEN(FROM_PROG_LEN(defined_origin[0]));
    msg->origin.tran.y = TO_EXT_LEN(FROM_PROG_LEN(defined_origin[1]));
    msg->origin.tran.z = TO_EXT_LEN(FROM_PROG_LEN(defined_origin[2]));
    for (int i = 0; i < 9; i++) { msg->rotation[i] = defined_rotation[i]; }
    msg->active = active;
    msg->kins_offset.tran.x = kins_shift[0];
    msg->kins_offset.tran.y = kins_shift[1];
    msg->kins_offset.tran.z = kins_shift[2];
    for (int i = 0; i < 9; i++) { msg->kins_rotation[i] = kins_rotation[i]; }
    interp_list.append(std::move(msg));
}

void SET_G5X_OFFSET(int index,
                    double x, double y, double z,
                    double a, double b, double c,
                    double u, double v, double w)
{
    CANON_POSITION pos(x,y,z,a,b,c,u,v,w);
    from_prog(pos);
    /* convert to mm units */
    canon.g5xOffset = pos;

    send_g5x_msg(index);
}

void SET_G92_OFFSET(double x, double y, double z,
                    double a, double b, double c,
                    double u, double v, double w) {
    /* convert to mm units */
    CANON_POSITION pos(x,y,z,a,b,c,u,v,w);
    from_prog(pos);

    canon.g92Offset = pos;

    send_g92_msg();
}

void USE_LENGTH_UNITS(CANON_UNITS in_unit)
{
    canon.lengthUnits = in_unit;

    emcStatus->task.programUnits = in_unit;
}

/* Free Space Motion */
void SET_TRAVERSE_RATE(double /*rate*/)
{
    // nothing need be done here
}

void SET_FEED_MODE(int spindle, int mode) {
    flush_segments();
    canon.feed_mode = mode;
    canon.spindle_num = spindle;
    if(canon.feed_mode == 0) STOP_SPEED_FEED_SYNCH();
}

void SET_FEED_RATE(double rate)
{

    if(canon.feed_mode) {
	START_SPEED_FEED_SYNCH(canon.spindle_num, rate, 1);
	canon.linearFeedRate = rate;
    } else {
	/* convert from /min to /sec */
	rate /= 60.0;


	/* convert to traj units (mm & deg) if needed */
	double newLinearFeedRate = FROM_PROG_LEN(rate),
	       newAngularFeedRate = FROM_PROG_ANG(rate);

	if(newLinearFeedRate != canon.linearFeedRate
		|| newAngularFeedRate != canon.angularFeedRate)
	    flush_segments();

	canon.linearFeedRate = newLinearFeedRate;
	canon.angularFeedRate = newAngularFeedRate;
    }
}

void SET_FEED_REFERENCE(CANON_FEED_REFERENCE /*reference*/)
{
    // nothing need be done here
}

/**
 * Get the shortest linear axis displacement that the TP can handle as a discrete move.
 *
 * If this looks dirty, it's because it is. Canon runs in its own units, but
 * the TP uses user units. Therefore, the minimum displacement has to be
 * computed the same way, with the same threshold, or short moves do strange
 * things (accel violations or infinite pauses).
 *
 * @todo revisit this when the TP is overhauled to use a consistent set of internal units.
 */
static double getMinLinearDisplacement()
{
    return FROM_EXT_LEN(CART_FUZZ);
}

/**
 * Equivalent of getMinLinearDisplacement for rotary axes.
 */
static double getMinAngularDisplacement()
{
    return FROM_EXT_ANG(CART_FUZZ);
}

#ifndef MIN
#define MIN(a,b) ((a)<(b)?(a):(b))
#endif

#ifndef MIN3
#define MIN3(a,b,c) (MIN(MIN((a),(b)),(c)))
#endif
 
#ifndef MIN9
#define MIN9(a,b,c,d,e,f,g,h,i) (MIN3((MIN3(a,b,c)),(MIN3(d,e,f)),(MIN3(g,h,i))))
#endif

#ifndef MAX
#define MAX(a,b) ((a)>(b)?(a):(b))
#endif

#ifndef MAX3
#define MAX3(a,b,c) (MAX(MAX((a),(b)),(c)))
#endif

#ifndef MAX4
#define MAX4(a,b,c,d) (MAX(MAX3((a),(b),(c)),(d)))
#endif

#ifndef MAX9
#define MAX9(a,b,c,d,e,f,g,h,i) (MAX3((MAX3(a,b,c)),(MAX3(d,e,f)),(MAX3(g,h,i))))
#endif

static int __attribute__((unused)) findMinMoveJoint(double &dx,
                                 double &dy,
                                 double &dz,
                                 double &da,
                                 double &db,
                                 double &dc,
                                 double &du,
                                 double &dv,
                                 double &dw
                                 )
{
    int saxis = 0;
    double smoveL = dx==0?1e9:dx;
    if(dy != 0 && dy < smoveL){smoveL = dy, saxis = 1;}
    if(dz != 0 && dz < smoveL){smoveL = dz, saxis = 2;}
    if(da != 0 && da < smoveL){smoveL = da, saxis = 3;}
    if(db != 0 && db < smoveL){smoveL = db, saxis = 4;}
    if(dc != 0 && dc < smoveL){smoveL = dc, saxis = 5;}
    if(du != 0 && du < smoveL){smoveL = du, saxis = 6;}
    if(dv != 0 && dv < smoveL){smoveL = dv, saxis = 7;}
    if(dw != 0 && dw < smoveL){smoveL = dw, saxis = 8;}
    return saxis;
}
/**
 * A straight move from canon.endPoint: per axis distance, the axes that
 * move, the axes it is measured along and its length.  Sets
 * canon.cartesian_move and canon.angular_move.
 */
struct StraightSpan {
    double d[9];
    unsigned moving;
    unsigned measured;
    double length;
};

static StraightSpan getStraightSpan(double x, double y, double z,
                                    double a, double b, double c,
                                    double u, double v, double w)
{
    const double end[9] = {x, y, z, a, b, c, u, v, w};
    const double start[9] = {canon.endPoint.x, canon.endPoint.y, canon.endPoint.z,
                             canon.endPoint.a, canon.endPoint.b, canon.endPoint.c,
                             canon.endPoint.u, canon.endPoint.v, canon.endPoint.w};
    const double tiny_linear = getMinLinearDisplacement();
    const double tiny_angular = getMinAngularDisplacement();
    StraightSpan span;

    span.moving = 0;
    for (int n = 0; n < 9; n++) {
        span.d[n] = fabs(end[n] - start[n]);
        if (!axis_valid(n) || span.d[n] < (AXIS_ANG(n) ? tiny_angular : tiny_linear)) {
            span.d[n] = 0.0;
        }
        if (span.d[n] > 0.0) {
            span.moving |= 1u << n;
        }
    }
    canon.cartesian_move = (span.moving & ~kinds.angular) != 0;
    canon.angular_move = (span.moving & kinds.angular) != 0;
    span.measured = axisKindsMeasured(kinds, span.moving);
    span.length = axisKindsLength(span.measured, span.d);

    if(debug_velacc)
        printf("getStraightSpan dx %g dy %g dz %g da %g db %g dc %g du %g dv %g dw %g length %g\n",
               span.d[0], span.d[1], span.d[2], span.d[3], span.d[4], span.d[5],
               span.d[6], span.d[7], span.d[8], span.length);
    return span;
}

/**
 * Motion measures a line along X Y Z, else U V W, else A B C, whatever the
 * axis types.  Motion's length over canon's: 1 with the default types.
 */
static double motionLengthRatio(const StraightSpan &span)
{
    unsigned tier;

    if (span.moving & 0x007u) {
        tier = 0x007u;
    } else if (span.moving & 0x1c0u) {
        tier = 0x1c0u;
    } else if (span.moving & 0x038u) {
        tier = 0x038u;
    } else {
        return 1.0;
    }
    unsigned tier_angular = tier & kinds.angular;
    if (tier == span.measured && (tier_angular == 0 || tier_angular == tier)) {
        return 1.0;
    }
    double ext[9];
    for (int n = 0; n < 9; n++) {
        ext[n] = TO_EXT_AX(n, span.d[n]);
    }
    double own = axisKindsMeasuredAngular(kinds, span.measured) ?
        TO_EXT_ANG(span.length) : TO_EXT_LEN(span.length);
    if (own <= 0.0) {
        return 1.0;
    }
    return axisKindsLength(tier, ext) / own;
}

// Scale the rates to motion's length.  The max velocity slider caps canon's
// length too; a move measured in degrees it does not cap (0).
template <class M> static void toMotionLength(M &msg, const StraightSpan &span)
{
    double ratio = motionLengthRatio(span);

    msg.vel *= ratio;
    msg.ini_maxvel *= ratio;
    msg.acc *= ratio;
    msg.ini_maxjerk *= ratio;
    msg.vlimit_scale = axisKindsMeasuredAngular(kinds, span.measured) ? 0.0 : ratio;
}

/**
 * Get the limiting jerk for a displacement from the current position to the
 * given position: the path jerk at which the first axis reaches its own.
 */
static double getStraightJerk(double x, double y, double z,
                               double a, double b, double c,
                               double u, double v, double w){

    StraightSpan span = getStraightSpan(x, y, z, a, b, c, u, v, w);
    double tmax = 0.0;

    // For jerk-limited motion: d = (1/6)*j*t³, so t = cbrt(6*d/j)
    // We use t = cbrt(d/j) as a characteristic time (omitting the constant factor,
    // which cancels out when we compute path jerk = dtot / tmax³)
    for (int n = 0; n < 9; n++) {
        if (span.d[n]) {
            tmax = std::max(tmax, cbrt(span.d[n] / FROM_EXT_AX(n, emcAxisGetMaxJerk(n))));
        }
    }
    if (tmax > 0.0) {
        return span.length / (tmax * tmax * tmax);
    }
    return 0.0; // a move to nowhere
}

//----------------------------------------------------------------------
// The kinematics ahead of motion: what the joints allow a segment.
//
// A segment is planned in world coordinates against the [AXIS_L]
// velocity and acceleration limits, which say nothing about the joints
// once the kinematics is not the identity: a turn of a tilted head under
// the tool centre point swings a carriage through a circle the head's
// own limit never mentions.  So every segment is also sampled through
// the module's Jacobian here, on the kinematics type and the tool offset
// the program is under (canon runs ahead of motion, so neither is what
// the machine has reached), and its velocity and acceleration are
// lowered to what the slowest joint can follow.  The module is the one
// motion runs, loaded through the non-RT loader in kinematics_userspace/
// the first time a segment asks.  A module that runs only in realtime,
// and a kinematics type that is the identity, cap nothing.
//
// The same samples follow every joint against its travel.  Motion checks
// the joints at the end of a move only, so a tilted head turning under
// the tool centre point can swing a carriage past its limit in the middle
// of a move whose ends are both inside; motion then stops on the soft
// limit partway through it, with the joint past the limit.  Here such a
// move is refused before it is sent: it is dropped, every move after it
// is dropped too, since one sent after it would start from where the
// dropped one began, and task fails the line with the reason.
//----------------------------------------------------------------------

// The HAL component the module is loaded on, canon's and the
// interpreter's alike: the module reads the geometry from the pins of
// the one motion runs, so HAL has to be mapped.
static struct {
    bool tried;                 // the component was asked for, once
    int comp_id;
    char name[HAL_NAME_LEN + 1];
    char module[LINELEN];       // [KINS] KINEMATICS
    int joints;                 // [KINS] JOINTS
    const char *why;            // why there is no component
    double pole_limit;          // [KINS] POLE_LIMIT, degrees, 0 for none
} khal = { false, -1, {}, {}, 0, NULL, 0.0 };

static bool kins_hal(void)
{
    if (khal.tried) { return khal.comp_id >= 0; }
    khal.tried = true;
    linuxcnc::IniFile ini(emc_inifile);
    if (!ini) {
        khal.why = "the INI file cannot be read";
        return false;
    }
    auto module = ini.findString("KINEMATICS", "KINS");
    khal.joints = ini.findIntV("JOINTS", "KINS", 0);
    if (!module) {
        khal.why = "the INI file names no [KINS] KINEMATICS";
        return false;
    }
    if (khal.joints < 1) {
        khal.why = "the INI file gives no [KINS] JOINTS";
        return false;
    }
    khal.pole_limit = ini.findRealV("POLE_LIMIT", "KINS", 0.0, 0.0, 90.0);
    snprintf(khal.module, sizeof(khal.module), "%s", module->c_str());
    snprintf(khal.name, sizeof(khal.name), "canon.%d", (int)getpid());
    khal.comp_id = hal_init(khal.name);
    if (khal.comp_id < 0) {
        khal.why = "HAL cannot be connected to (is realtime running?)";
        return false;
    }
    hal_ready(khal.comp_id);
    return true;
}

// a module of the caller's own, apart from canon's: each interpreter sets
// its own kinematics type and tool offset, running ahead of canon
void *GET_EXTERNAL_KINEMATICS(const KinematicsUserOps **ops, const char **why)
{
    KinematicsUserContext *ctx = NULL;
    const char *reason = NULL;

    if (!kins_hal()) {
        reason = khal.why;
    } else {
        ctx = kinematicsUserInitString(khal.module, khal.joints, khal.comp_id, khal.name);
        if (!ctx) {
            reason = "the module cannot be loaded here";
        } else if (kinematicsUserIsRtOnly(ctx)) {
            kinematicsUserFree(ctx);
            ctx = NULL;
            reason = "the module runs only in realtime";
        }
    }
    if (ops) { *ops = &kinematicsUserOps; }
    if (why) { *why = reason; }
    return ctx;
}

// the pin, signal or param named, in that order, as a number
int GET_EXTERNAL_HAL_VALUE(const char *name, double *value)
{
    hal_query_t q = {};
    hal_query_value_u v;
    hal_type_t t;

    q.name = name;
    q.qtype = HAL_QTYPE_PIN;
    if (hal_get_p(&q, NULL, NULL) == 0) {
        v = q.pp.value;
        t = q.pp.type;
    } else {
        q = {};
        q.name = name;
        if (hal_get_s(&q, NULL, NULL) == 0) {
            v = q.sig.value;
            t = q.sig.type;
        } else {
            q = {};
            q.name = name;
            q.qtype = HAL_QTYPE_PARAM;
            int rv = hal_get_p(&q, NULL, NULL);
            if (rv != 0) { return rv == -EFAULT ? rv : -ENOENT; }
            v = q.pp.value;
            t = q.pp.type;
        }
    }
    switch (t) {
    case HAL_BOOL: *value = (double)v.b; return 0;
    case HAL_UINT: *value = (double)v.u; return 0;
    case HAL_SINT: *value = (double)v.s; return 0;
    case HAL_REAL: *value = (double)v.r; return 0;
    default: return -EINVAL;
    }
}

// where a joint would leave its travel along a segment, joint -1 for nowhere
struct KinsTravel {
    int joint;
    int side;                   // 1 past MAX_LIMIT, -1 past MIN_LIMIT
    double limit;               // the limit, as motion held it
    double pos;                 // where the joint would be
    double at;                  // the fraction of the segment it is found at
};

// the first move refused, until task takes it
static struct {
    bool pending;
    int line;                   // of the move dropped for it, -1 until then
    KinsTravel travel;
} refusal = { false, -1, { -1, 0, 0.0, 0.0, 0.0 } };

static struct {
    KinematicsUserContext *ctx;
    bool tried;                 // loading was attempted, once
    int type;                   // the kinematics type the program is in, -1 for the machine's
    double joints[EMCMOT_MAX_JOINTS];   // the joints at canon.endPoint, as far as canon knows
    bool in_arc;                // ARC_FEED caps the arc itself; the straight helpers stand back
    bool cutting;               // reading a straight move to cut it: no warnings yet
    bool debug;                 // EMCCANON_KINS_DEBUG in the environment: say what every segment got
    motion_planning::SegmentCapLimits limits;
    // the last straight segment's answer, since its velocity and its
    // acceleration are asked for separately
    struct {
        bool valid;
        EmcPose start, end;
        bool capped;
        double vel, acc;
        KinsTravel travel;
        motion_planning::SegmentCap cap;    // all of it, for cutting the segment
    } memo;
} kins = { NULL, false, -1, {}, false, false, false, {}, { false, {}, {}, false, 0.0, 0.0, { -1, 0, 0.0, 0.0, 0.0 }, {} } };

// the machine's own module, once
static bool kins_load(void)
{
    int j;

    if (kins.tried) { return kins.ctx != NULL; }
    kins.tried = true;
    if (!kins_hal()) { return false; }
    kins.ctx = kinematicsUserInitString(khal.module, khal.joints, khal.comp_id, khal.name);
    if (kins.ctx && kinematicsUserIsRtOnly(kins.ctx)) {
        kinematicsUserFree(kins.ctx);
        kins.ctx = NULL;
    }
    if (!kins.ctx) { return false; }
    // the joint limits as the INI gives them; one left out binds nothing
    kins.limits.joints = kinematicsUserGetNumJoints(kins.ctx);
    for (j = 0; j < KINEMATICS_USER_MAX_JOINTS; j++) {
        double vel = j < kins.limits.joints ? emcJointGetMaxVelocity(j) : 0.0;
        double acc = j < kins.limits.joints ? emcJointGetMaxAcceleration(j) : 0.0;
        kins.limits.vel[j] = vel > 0.0 ? vel : SEGMENT_CAP_NONE;
        kins.limits.acc[j] = acc > 0.0 ? acc : SEGMENT_CAP_NONE;
    }
    // kins.joints are not touched: a joint move sent before this first
    // load has already said where the joints are, and at a pole the point
    // alone cannot tell
    kins.debug = getenv("EMCCANON_KINS_DEBUG") != NULL;
    if (kins.debug) {
        fprintf(stderr, "canon kins: %s, %d joints, limits", khal.module, kins.limits.joints);
        for (j = 0; j < kins.limits.joints; j++) {
            fprintf(stderr, " %g/%g", kins.limits.vel[j], kins.limits.acc[j]);
        }
        fprintf(stderr, "\n");
    }
    return true;
}

// the module on the type and the tool offset the program is under, or
// NULL where there is nothing to cap with
static KinematicsUserContext *kins_here(void)
{
    int type = kins.type >= 0 ? kins.type : GET_EXTERNAL_KINS_TYPE();
    int flags = GET_EXTERNAL_KINS_TYPE_FLAGS(type);
    EmcPose tool;

    // the identity, whether the module as a whole is one or the type in
    // force is, needs no module loaded to know the joints are the axes
    if (GET_EXTERNAL_KINEMATICS_IDENTITY()) { return NULL; }
    if (flags >= 0 && (flags & KINSTYPE_IDENTITY)) { return NULL; }
    if (!kins_load()) { return NULL; }
    if (kinematicsUserSetType(kins.ctx, type) != 0) { return NULL; }
    if (kinematicsUserIsIdentity(kins.ctx)) { return NULL; }
    tool = to_ext_pose(canon.toolOffset.tran.x, canon.toolOffset.tran.y, canon.toolOffset.tran.z,
                       canon.toolOffset.a, canon.toolOffset.b, canon.toolOffset.c,
                       canon.toolOffset.u, canon.toolOffset.v, canon.toolOffset.w);
    kinematicsUserSetTool(kins.ctx, &tool);
    return kins.ctx;
}

// whether two machine points are the same, to a hair either way
static bool kins_same(const EmcPose *a, const EmcPose *b)
{
    const double tol = 1e-6;

    return fabs(a->tran.x - b->tran.x) < tol && fabs(a->tran.y - b->tran.y) < tol
        && fabs(a->tran.z - b->tran.z) < tol
        && fabs(a->a - b->a) < tol && fabs(a->b - b->b) < tol && fabs(a->c - b->c) < tol
        && fabs(a->u - b->u) < tol && fabs(a->v - b->v) < tol && fabs(a->w - b->w) < tol;
}

// the joints at the start of a segment, as far as canon can know ahead of
// motion: the ones it holds while they still explain the point, since a
// point does not name one joint set, else the joints the machine stands
// in if those do, else the inverse iterated to a fixed point
static void kins_seed(KinematicsUserContext *ctx, const EmcPose *start)
{
    double standing[EMCMOT_MAX_JOINTS] = {0};
    EmcPose seeded = *start;
    int i, n, pass;

    if (kinematicsUserForward(ctx, kins.joints, &seeded) == 0 && kins_same(&seeded, start)) { return; }
    n = GET_EXTERNAL_JOINT_POSITIONS(standing, EMCMOT_MAX_JOINTS);
    if (n > 0) {
        seeded = *start;
        if (kinematicsUserForward(ctx, standing, &seeded) == 0 && kins_same(&seeded, start)) {
            for (i = 0; i < EMCMOT_MAX_JOINTS; i++) { kins.joints[i] = standing[i]; }
            return;
        }
    }
    for (pass = 0; pass < 8; pass++) {
        double prev[EMCMOT_MAX_JOINTS], worst = 0.0;
        for (i = 0; i < EMCMOT_MAX_JOINTS; i++) { prev[i] = kins.joints[i]; }
        if (kinematicsUserInverse(ctx, start, kins.joints) != 0) { return; }
        for (i = 0; i < EMCMOT_MAX_JOINTS; i++) { worst = fmax(worst, fabs(kins.joints[i] - prev[i])); }
        if (worst < 1e-9) { break; }
    }
}

// how many points to sample a segment at
static int kins_samples(const EmcPose *start, const EmcPose *end, double sweep_deg)
{
    return motion_planning::segmentSamples(start, end, sweep_deg, kinds.angular);
}

// the travel motion holds the joints to now, MIN_LIMIT and MAX_LIMIT or
// what the ini.N pins have made of them since, on the joints that are
// homed: the position of one that is not means nothing to its limits
static void kins_travel_limits(void)
{
    for (int j = 0; j < kins.limits.joints; j++) {
        bool homed = emcStatus->motion.joint[j].homed;
        kins.limits.min[j] = homed ? emcStatus->motion.joint[j].minPositionLimit : -HUGE_VAL;
        kins.limits.max[j] = homed ? emcStatus->motion.joint[j].maxPositionLimit : HUGE_VAL;
    }
}

// what the joints allow along a segment, in the machine's units per second
// of the path parameter canon plans it with, false where nothing binds,
// and where along it a joint would leave its travel
static bool kins_cap(KinematicsUserContext *ctx, const EmcPose *start, const EmcPose *end,
                     double length, int samples, motion_planning::SegmentPoseFn pose_at, void *arg,
                     double *vel, double *acc, KinsTravel *travel,
                     motion_planning::SegmentCap *whole = NULL, double free_vel = SEGMENT_CAP_NONE)
{
    motion_planning::SegmentCap cap;
    struct timespec t0, t1;

    travel->joint = -1;
    kins_seed(ctx, start);
    kins_travel_limits();
    if (kins.debug) { clock_gettime(CLOCK_MONOTONIC, &t0); }
    if (motion_planning::segmentCap(ctx, &kins.limits, length, samples, pose_at, arg, kins.joints, &cap, free_vel) != 0) {
        CANON_ERROR(fmt::format("the kinematics cannot reach the move to X{:.3f} Y{:.3f} Z{:.3f} A{:.3f} B{:.3f} C{:.3f}, the joints are not checked along it",
                    end->tran.x, end->tran.y, end->tran.z, end->a, end->b, end->c));
        return false;
    }
    if (cap.unanswered) {
        CANON_ERROR(fmt::format("the kinematics cannot reach {} of {} points on the move to X{:.3f} Y{:.3f} Z{:.3f} A{:.3f} B{:.3f} C{:.3f}, the joints are not checked there",
                    cap.unanswered, cap.samples, end->tran.x, end->tran.y, end->tran.z, end->a, end->b, end->c));
    }
    // a pole: some joint would have to move at any speed at all for the
    // path to advance, and the move crawls rather than being dropped,
    // since a dropped segment would send the next one along another path;
    // not while the move is being cut, the pieces say it if it still holds,
    // the ones that take a while
    if (cap.vel_joint >= 0 && cap.vel < 1e-3 && length > cap.vel && !kins.cutting) {
        CANON_ERROR(fmt::format("joint {} cannot follow the move to X{:.3f} Y{:.3f} Z{:.3f} A{:.3f} B{:.3f} C{:.3f} near {:.0f}% of its length: the kinematics is singular there and the move crawls",
                    cap.vel_joint, end->tran.x, end->tran.y, end->tran.z, end->a, end->b, end->c, 100.0 * cap.vel_at));
    }
    if (cap.travel_joint >= 0) {
        travel->joint = cap.travel_joint;
        travel->side = cap.travel_side;
        travel->limit = cap.travel_side > 0 ? kins.limits.max[cap.travel_joint]
                                            : kins.limits.min[cap.travel_joint];
        travel->pos = cap.travel_pos;
        travel->at = cap.travel_at;
    }
    if (kins.debug) {
        clock_gettime(CLOCK_MONOTONIC, &t1);
        fprintf(stderr, "canon kins: %.0f us: to X%.3f Y%.3f Z%.3f A%.3f B%.3f C%.3f length %.3f in %d samples: vel %.3f (joint %d at %.2f) acc %.3f (joint %d), %d unanswered, travel left by joint %d at %.2f; seed",
                1e6 * (t1.tv_sec - t0.tv_sec) + 1e-3 * (t1.tv_nsec - t0.tv_nsec),
                end->tran.x, end->tran.y, end->tran.z, end->a, end->b, end->c, length, cap.samples,
                cap.vel, cap.vel_joint, cap.vel_at, cap.acc, cap.acc_joint, cap.unanswered,
                cap.travel_joint, cap.travel_at);
        for (int j = 0; j < kins.limits.joints; j++) { fprintf(stderr, " %.3f", kins.joints[j]); }
        if (cap.warp) {
            fprintf(stderr, "; swing at %.9f width %.3g, angle %.4f to %.4f matched at %.4f, %.7f to %.7f",
                    cap.warp_at, cap.warp_width, cap.warp_from, cap.warp_to, cap.warp_match, cap.warp_lo, cap.warp_hi);
        }
        fprintf(stderr, "; jump %d at %.9f, %d cuts", cap.jump, cap.jump_at, cap.cuts);
        for (int i = 0; i < cap.cuts; i++) { fprintf(stderr, " %.7f", cap.cut_at[i]); }
        fprintf(stderr, "\n");
    }
    *vel = cap.vel;
    *acc = cap.acc;
    if (whole) { *whole = cap; }
    return cap.vel_joint >= 0 || cap.acc_joint >= 0;
}

// a segment a joint would leave its travel along refuses the move, the
// first one only: the moves after it are dropped with it
static void kins_refuse(const KinsTravel *travel)
{
    if (travel->joint < 0 || refusal.pending) { return; }
    refusal.pending = true;
    refusal.line = -1;
    refusal.travel = *travel;
}

// whether the straight move being cut is a feed, held to its feed rate
static bool kins_feed;

// A piece beside a pole is read, and run by motion, by the angle of the
// swing there, not evenly along its length: from one angle to another of
// the arctangent the swinging joint follows, its progress stretched so
// that the path is as fast per unit of it as on a plain piece where the
// swing's stretch ends.
static struct {
    bool on;
    double from, to;
    double stretch;
    // the path is slower per unit of the piece's progress nearer the
    // middle of the swing: how much faster than a plain piece its
    // progress may go for the path to keep to a feed or an axis limit, at
    // the end where it is fastest, and at the middle
    double gain, most;
} kins_warp;

struct KinsWarpLine {
    motion_planning::SegmentLine line;
    double from, to;
};

static void kins_warp_pose(double f, EmcPose *pose, void *arg)
{
    const KinsWarpLine *warp = (const KinsWarpLine *)arg;
    double from = tan(warp->from), to = tan(warp->to);

    motion_planning::segmentLinePose((tan(warp->from + f * (warp->to - warp->from)) - from) / (to - from), pose, (void *)&warp->line);
}

template <class M> static void kins_warp_msg(M &msg)
{
    msg.warp[0] = kins_warp.on ? kins_warp.from : 0.0;
    msg.warp[1] = kins_warp.on ? kins_warp.to : 0.0;
    msg.warp[2] = kins_warp.on ? kins_warp.stretch : 0.0;
}

// A move beside a pole steered through it ([KINS] POLE_LIMIT): its rotary
// joints go straight from the ones it starts on to the ones the inverse
// finds for its end from those, on the far side of the pole, the tool
// points where they put it, and the tip stays on the line.
static struct {
    bool on;
    int n;
    int joint[EMCMOT_STEER_JOINTS];
    double from[EMCMOT_STEER_JOINTS], to[EMCMOT_STEER_JOINTS];
    double start[EMCMOT_MAX_JOINTS];    // all the joints at the start
} kins_steer;

static void kins_steer_joints(double f, const double *along, double *joints)
{
    for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { joints[j] = along[j]; }
    for (int i = 0; i < kins_steer.n; i++) {
        joints[kins_steer.joint[i]] = kins_steer.from[i] + f * (kins_steer.to[i] - kins_steer.from[i]);
    }
}

struct KinsSteerLine {
    motion_planning::SegmentLine line;
    KinematicsUserContext *ctx;
};

// the point of a steered move: the tip on the line, the tool where the
// steered joints point it, as motion has it every servo cycle
static void kins_steer_pose(double f, EmcPose *pose, void *arg)
{
    const KinsSteerLine *steer = (const KinsSteerLine *)arg;
    double joints[EMCMOT_MAX_JOINTS];
    EmcPose dir;

    motion_planning::segmentLinePose(f, pose, (void *)&steer->line);
    dir = *pose;
    kins_steer_joints(f, kins_steer.start, joints);
    if (kinematicsUserForward(steer->ctx, joints, &dir) == 0) {
        pose->a = dir.a;
        pose->b = dir.b;
        pose->c = dir.c;
    }
}

template <class M> static void kins_steer_msg(M &msg)
{
    for (int i = 0; i < EMCMOT_STEER_JOINTS; i++) {
        const bool on = kins_steer.on && i < kins_steer.n;
        msg.steer[i] = on ? kins_steer.joint[i] : -1;
        msg.steer[EMCMOT_STEER_JOINTS + i] = on ? kins_steer.from[i] : 0.0;
        msg.steer[2 * EMCMOT_STEER_JOINTS + i] = on ? kins_steer.to[i] : 0.0;
    }
}

// the cap on a straight segment from canon.endPoint, in the machine's
// units per second of the parameter getStraightVelocity() plans it with,
// the length along the axes getStraightSpan() measures
static bool kins_straight_cap(double x, double y, double z,
                              double a, double b, double c,
                              double u, double v, double w,
                              double *vel, double *acc)
{
    KinematicsUserContext *ctx;
    KinsWarpLine warp;
    motion_planning::SegmentLine &line = warp.line;
    KinsSteerLine steer;
    double length, tmax = 0.0, free_vel = SEGMENT_CAP_NONE;
    int samples;

    if (kins.in_arc) { return false; }
    line.start = to_ext_pose(canon.endPoint);
    line.end = to_ext_pose(x, y, z, a, b, c, u, v, w);
    if (kins.memo.valid && kins_same(&kins.memo.start, &line.start) && kins_same(&kins.memo.end, &line.end)) {
        kins_refuse(&kins.memo.travel);
        *vel = kins.memo.vel;
        *acc = kins.memo.acc;
        return kins.memo.capped;
    }
    ctx = kins_here();
    if (!ctx) { return false; }
    // the length getStraightVelocity() plans the segment along
    StraightSpan span = getStraightSpan(x, y, z, a, b, c, u, v, w);
    if (!span.moving) {
        return false;
    }
    length = axisKindsMeasuredAngular(kinds, span.measured) ?
        TO_EXT_ANG(span.length) : TO_EXT_LEN(span.length);
    kins.memo.valid = true;
    kins.memo.start = line.start;
    kins.memo.end = line.end;
    // for a move being cut, the velocity the axis limits alone give it, as
    // getStraightVelocity() reads it, or its feed: a cap above it changes
    // nothing
    for (int n = 0; n < 9; n++) {
        if (span.d[n]) { tmax = fmax(tmax, span.d[n] / FROM_EXT_AX(n, emcAxisGetMaxVelocity(n))); }
    }
    if (kins.cutting && tmax > 0.0) { free_vel = length / tmax; }
    if (kins.cutting && kins_feed) {
        double feed = !canon.cartesian_move && canon.angular_move ? canon.angularFeedRate : canon.linearFeedRate;
        if (feed > 0.0) { free_vel = fmin(free_vel, toExtVel(feed)); }
    }
    samples = kins_samples(&line.start, &line.end, 0.0);
    if (kins_steer.on) {
        steer.line = line;
        steer.ctx = ctx;
        kins.memo.capped = kins_cap(ctx, &line.start, &line.end, length, samples,
                                    kins_steer_pose, &steer, &kins.memo.vel, &kins.memo.acc,
                                    &kins.memo.travel, &kins.memo.cap, free_vel);
    } else if (kins_warp.on) {
        // a sample every few degrees of the swing
        free_vel *= kins_warp.most;
        warp.from = kins_warp.from;
        warp.to = kins_warp.to;
        samples += (int)ceil((warp.to - warp.from) * 18.0 / M_PI);
        if (samples > SEGMENT_CAP_MAX_SAMPLES) { samples = SEGMENT_CAP_MAX_SAMPLES; }
        kins.memo.capped = kins_cap(ctx, &line.start, &line.end, length * kins_warp.stretch, samples,
                                    kins_warp_pose, &warp, &kins.memo.vel, &kins.memo.acc,
                                    &kins.memo.travel, &kins.memo.cap, free_vel);
    } else {
        kins.memo.capped = kins_cap(ctx, &line.start, &line.end, length, samples,
                                    motion_planning::segmentLinePose, &line, &kins.memo.vel, &kins.memo.acc,
                                    &kins.memo.travel, &kins.memo.cap, free_vel);
    }
    kins_refuse(&kins.memo.travel);
    *vel = kins.memo.vel;
    *acc = kins.memo.acc;
    return kins.memo.capped;
}

// the cap on an arc from canon.endPoint, in the machine's units per
// second of the XYZ length ARC_FEED plans it with
static bool kins_arc_cap(const PM_CARTESIAN &center, const PM_CARTESIAN &normal,
                         const PM_CARTESIAN &end_xyz, const CANON_POSITION &endpt,
                         int rotation, double length, double full_angle,
                         double *vel, double *acc)
{
    KinematicsUserContext *ctx = kins_here();
    motion_planning::SegmentArc arc;
    KinsTravel travel;
    bool capped;

    if (!ctx || length <= 0.0) { return false; }
    arc.ends.start = to_ext_pose(canon.endPoint);
    arc.ends.end = to_ext_pose(endpt);
    arc.scale = TO_EXT_LEN(1.0);
    arc.line = rotation == 0;
    if (!arc.line) {
        PmCartesian s = { canon.endPoint.x, canon.endPoint.y, canon.endPoint.z };
        PmCartesian e = { end_xyz.x, end_xyz.y, end_xyz.z };
        PmCartesian c = { center.x, center.y, center.z };
        PmCartesian n = { normal.x, normal.y, normal.z };
        if (pmCircleInit(&arc.circle, &s, &e, &c, &n, rotation > 0 ? rotation - 1 : rotation) != 0) {
            return false;
        }
    }
    capped = kins_cap(ctx, &arc.ends.start, &arc.ends.end, TO_EXT_LEN(length),
                      kins_samples(&arc.ends.start, &arc.ends.end, fabs(full_angle) * 180.0 / M_PI),
                      motion_planning::segmentArcPose, &arc, vel, acc, &travel);
    kins_refuse(&travel);
    return capped;
}

// A straight move is sent in pieces where the joints ask for it.  Where
// the cap changes along it, as beside a pole, where a rotary swings and
// the cap grows with the distance from it, the line is cut into pieces
// that each hold caps close to one another: they are on one line and
// meet tangent, so the planner runs on through them, each at its own cap.
// Where a joint jumps at a point and its far side places the same pose,
// a pole, it is turned there first as a joint move, the machine standing
// still: no velocity cap can make a jump.
typedef void (*KinsStraightSend)(int line_number, const StateTag &tag, const CANON_POSITION &to);

// how deep a move is cut again at its jumps, and how many times it is
// read for them at most
enum { KINS_PIECE_DEPTH = 4, KINS_PIECES = 32 };
static int kins_pieces_left;

static CANON_POSITION kins_between(const CANON_POSITION &a, const CANON_POSITION &b, double f)
{
    return CANON_POSITION(a.x + f * (b.x - a.x), a.y + f * (b.y - a.y), a.z + f * (b.z - a.z),
                          a.a + f * (b.a - a.a), a.b + f * (b.b - a.b), a.c + f * (b.c - a.c),
                          a.u + f * (b.u - a.u), a.v + f * (b.v - a.v), a.w + f * (b.w - a.w));
}

// the cap of the straight move from canon.endPoint, all of it, false where
// it was not read; the joints canon holds are left at the start, where the
// move is to be cut, and the ones the move ends on are handed out
static bool kins_line_plan(const CANON_POSITION &to, motion_planning::SegmentCap *cap, double *ends = NULL)
{
    double held[EMCMOT_MAX_JOINTS], vel, acc;
    EmcPose start = to_ext_pose(canon.endPoint), end = to_ext_pose(to);

    for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { held[j] = kins.joints[j]; }
    kins.memo.valid = false;
    kins.cutting = true;
    kins_straight_cap(to.x, to.y, to.z, to.a, to.b, to.c, to.u, to.v, to.w, &vel, &acc);
    kins.cutting = false;
    if (!kins.memo.valid || !kins_same(&kins.memo.start, &start) || !kins_same(&kins.memo.end, &end)) {
        return false;
    }
    *cap = kins.memo.cap;
    // read again as it is sent, cut or not, so that what it says is said
    // once, of the move that goes
    for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) {
        if (ends) { ends[j] = kins.joints[j]; }
        kins.joints[j] = held[j];
    }
    kins.memo.valid = false;
    return true;
}

// whether the joints a move ends on along its path, along, are the ones
// motion finds for it: motion solves the end of a move from the joints
// the one before it ended on, and where a joint turns far along the move,
// half a turn of C, the solution nearest those is not the one the move
// gets to
static bool kins_lands(const CANON_POSITION &to, const double *along)
{
    double direct[EMCMOT_MAX_JOINTS];
    EmcPose start = to_ext_pose(canon.endPoint), end = to_ext_pose(to);
    KinematicsUserContext *ctx = kins_here();

    if (!ctx) { return true; }
    kins_seed(ctx, &start);
    for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { direct[j] = kins.joints[j]; }
    for (int pass = 0; pass < 8; pass++) {
        double prev[EMCMOT_MAX_JOINTS], worst = 0.0;
        for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { prev[j] = direct[j]; }
        if (kinematicsUserInverse(ctx, &end, direct) != 0) { return true; }
        for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { worst = fmax(worst, fabs(direct[j] - prev[j])); }
        if (worst < 1e-9) { break; }
    }
    for (int j = 0; j < kins.limits.joints; j++) {
        if (fabs(direct[j] - along[j]) > 1e-3) { return false; }
    }
    return true;
}

static bool kins_piece_lands(const CANON_POSITION &to)
{
    motion_planning::SegmentCap cap;
    double along[EMCMOT_MAX_JOINTS];

    if (!kins_line_plan(to, &cap, along) || cap.jump || cap.unanswered) { return true; }
    return kins_lands(to, along);
}

// a piece of a move that is cut, cut again in two while motion would
// not find the joints it ends on
static void kins_send_piece(KinsStraightSend send, int line_number, const StateTag &tag,
                            const CANON_POSITION &to, int depth = 0)
{
    if (depth < 3 && !kins_piece_lands(to)) {
        kins_send_piece(send, line_number, tag, kins_between(canon.endPoint, to, 0.5), depth + 1);
        kins_send_piece(send, line_number, tag, to, depth + 1);
        return;
    }
    send(line_number, tag, to);
}

// turn the joints that jump at a point to their far side, the machine
// standing still, where that places the same pose; false where it does not
static bool kins_pole_turn(int line_number, const StateTag &tag, const motion_planning::SegmentCap &cap)
{
    KinematicsUserContext *ctx = kins_here();
    EmcPose here = to_ext_pose(canon.endPoint), seen = here;
    double target[EMCMOT_MAX_JOINTS];
    int n = kins.limits.joints < EMCMOT_MAX_JOINTS ? kins.limits.joints : EMCMOT_MAX_JOINTS;

    if (!ctx) { return false; }
    for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { target[j] = j < n ? cap.jump_joints[j] : kins.joints[j]; }
    if (kinematicsUserForward(ctx, target, &seen) != 0 || !kins_same(&seen, &here)) { return false; }
    auto msg = std::make_unique<EMC_TRAJ_JOINT_MOVE>();
    msg->end = here;
    msg->have_joints = 1;
    for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { msg->joints[j] = target[j]; }
    msg->seconds = 0.0;
    interp_list.set_line_number(line_number);
    tag_and_send(std::move(msg), tag);
    for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { kins.joints[j] = target[j]; }
    kins.memo.valid = false;
    if (kins.debug) { fprintf(stderr, "canon kins: turned the joints at a pole\n"); }
    return true;
}

// the way the tool points at joints, as a unit vector in the work, from
// the frames the module reports; false where it reports none
static bool kins_tool_dir(KinematicsUserContext *ctx, const double *joints, double *dir)
{
    PmRotationMatrix work, tool;

    if (kinematicsUserWorkFrame(ctx, joints, &work) != 0 || kinematicsUserToolFrame(ctx, joints, &tool) != 0) {
        return false;
    }
    dir[0] = work.x.x * tool.z.x + work.x.y * tool.z.y + work.x.z * tool.z.z;
    dir[1] = work.y.x * tool.z.x + work.y.y * tool.z.y + work.y.z * tool.z.z;
    dir[2] = work.z.x * tool.z.x + work.z.y * tool.z.y + work.z.z * tool.z.z;
    return true;
}

// How close the tool comes to a pole along a straight move, and where:
// the angle between the tool and the axis of the rotary that carries the
// other, read as how fast turning that rotary turns the tool, which is the
// sine of it.  Evenly along the move, then closed in on the nearest; a
// move whose ends are further from the pole than the tool can turn along
// it is not looked into.  False where the module reports no frames or
// more or fewer than two rotaries orient the tool, or the move keeps
// further than within from the pole.
static const int KINS_NEAR_SAMPLES = 64, KINS_NEAR_STEPS = 40;
// the cap's samples can step over a pass closer than this, in degrees
static const double KINS_NEAR_POLE = 1.0;

static bool kins_pole_distance(KinematicsUserContext *ctx, int primary, const double *joints, double *by)
{
    const double step = 1e-3;   // degrees of the primary
    double turned[EMCMOT_MAX_JOINTS], a[3], b[3];

    for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { turned[j] = joints[j]; }
    turned[primary] += step;
    if (!kins_tool_dir(ctx, joints, a) || !kins_tool_dir(ctx, turned, b)) { return false; }
    *by = asin(fmin(1.0, sqrt((b[0] - a[0]) * (b[0] - a[0]) + (b[1] - a[1]) * (b[1] - a[1])
                              + (b[2] - a[2]) * (b[2] - a[2])) / (step * M_PI / 180.0)));
    return true;
}

static bool kins_pole_near_path(const EmcPose &start, const EmcPose &stop,
                                motion_planning::SegmentPoseFn pose_at, void *arg,
                                double within, double *near_at, double *near_by)
{
    KinematicsUserContext *ctx = kins_here();
    double joints[KINS_NEAR_SAMPLES + 1][EMCMOT_MAX_JOINTS], by[KINS_NEAR_SAMPLES + 1];
    int orient[2], best = 0;

    if (!ctx) { return false; }
    kins_seed(ctx, &start);
    if (kinematicsUserOrientJoints(ctx, kins.joints, &orient[0], &orient[1]) != 0) { return false; }
    // the tool turns no further along the move than its angles do, so it
    // comes no nearer the pole than half what the ends' distances leave
    {
        double end[EMCMOT_MAX_JOINTS], d0, d1;
        const double turn = fabs(stop.a - start.a) + fabs(stop.b - start.b) + fabs(stop.c - start.c);
        for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { end[j] = kins.joints[j]; }
        if (kinematicsUserInverse(ctx, &stop, end) != 0
            || !kins_pole_distance(ctx, orient[0], kins.joints, &d0)
            || !kins_pole_distance(ctx, orient[0], end, &d1)) {
            return false;
        }
        if (0.5 * ((d0 + d1) * 180.0 / M_PI - turn) > within) { return false; }
    }
    for (int k = 0; k <= KINS_NEAR_SAMPLES; k++) {
        EmcPose p;
        for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { joints[k][j] = k ? joints[k - 1][j] : kins.joints[j]; }
        pose_at((double)k / KINS_NEAR_SAMPLES, &p, arg);
        if (kinematicsUserInverse(ctx, &p, joints[k]) != 0 || !kins_pole_distance(ctx, orient[0], joints[k], &by[k])) {
            return false;
        }
        if (by[k] < by[best]) { best = k; }
    }
    // the nearest lies within a sample of the nearest sample: golden
    // section on the distance, which is smooth along the move
    {
        const double g = 0.5 * (sqrt(5.0) - 1.0);
        double lo = fmax(0.0, (best - 1.0) / KINS_NEAR_SAMPLES), hi = fmin(1.0, (best + 1.0) / KINS_NEAR_SAMPLES);
        double seed[EMCMOT_MAX_JOINTS];
        auto at = [&](double f) {
            double j[EMCMOT_MAX_JOINTS], d = by[best];
            EmcPose p;
            for (int i = 0; i < EMCMOT_MAX_JOINTS; i++) { j[i] = seed[i]; }
            pose_at(f, &p, arg);
            if (kinematicsUserInverse(ctx, &p, j) != 0 || !kins_pole_distance(ctx, orient[0], j, &d)) {
                return by[best];
            }
            return d;
        };
        for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { seed[j] = joints[best][j]; }
        double x1 = hi - g * (hi - lo), x2 = lo + g * (hi - lo), d1 = at(x1), d2 = at(x2);
        for (int n = 0; n < KINS_NEAR_STEPS; n++) {
            if (d1 < d2) { hi = x2; x2 = x1; d2 = d1; x1 = hi - g * (hi - lo); d1 = at(x1); }
            else { lo = x1; x1 = x2; d1 = d2; x2 = lo + g * (hi - lo); d2 = at(x2); }
        }
        *near_at = 0.5 * (lo + hi);
        *near_by = fmin(by[best], fmin(d1, d2)) * 180.0 / M_PI;
        if (by[best] * 180.0 / M_PI <= *near_by) { *near_at = (double)best / KINS_NEAR_SAMPLES; }
    }
    if (kins.debug) {
        fprintf(stderr, "canon kins: nearest the pole %.6f deg at %.7f\n", *near_by, *near_at);
    }
    return true;
}

static bool kins_pole_near(const CANON_POSITION &to, double within, double *near_at, double *near_by)
{
    motion_planning::SegmentLine line = { to_ext_pose(canon.endPoint), to_ext_pose(to) };

    return kins_pole_near_path(line.start, line.end, motion_planning::segmentLinePose, &line, within, near_at, near_by);
}

// Steer a move that passes beside a pole through it, where [KINS]
// POLE_LIMIT asks for it: the rotary joints go straight, so the one that
// would swing round beside the pole hardly turns, and the move runs as
// one line, stopping at both ends.  Only where the tool, all along the
// move, points within POLE_LIMIT of where the move points it, and where
// the kinematics solves the tip on the line with the steered joints as
// they are; false, and nothing sent, where it is not.
static const int KINS_STEER_SAMPLES = 64;

static bool kins_steer_through(KinsStraightSend send, int line_number, const StateTag &tag,
                               const CANON_POSITION &to, const motion_planning::SegmentCap &cap,
                               double near_at)
{
    KinematicsUserContext *ctx;
    motion_planning::SegmentLine line;
    double start[EMCMOT_MAX_JOINTS], along[EMCMOT_MAX_JOINTS], end[EMCMOT_MAX_JOINTS];
    int orient[2];
    const double limit = khal.pole_limit * M_PI / 180.0;
    std::vector<double> at;

    if (limit <= 0.0 || canon.spindle[canon.spindle_num].synched) { return false; }
    ctx = kins_here();
    if (!ctx) { return false; }
    line.start = to_ext_pose(canon.endPoint);
    line.end = to_ext_pose(to);
    kins_seed(ctx, &line.start);
    for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { start[j] = along[j] = kins.joints[j]; }
    // the end as motion solves it from the start
    for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { end[j] = start[j]; }
    for (int pass = 0; pass < 8; pass++) {
        double prev[EMCMOT_MAX_JOINTS], worst = 0.0;
        for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { prev[j] = end[j]; }
        if (kinematicsUserInverse(ctx, &line.end, end) != 0) { return false; }
        for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { worst = fmax(worst, fabs(end[j] - prev[j])); }
        if (worst < 1e-9) { break; }
    }
    // the two rotaries that point the tool
    if (kinematicsUserOrientJoints(ctx, start, &orient[0], &orient[1]) != 0) { return false; }
    for (int i = 0; i < 2; i++) {
        kins_steer.joint[i] = orient[i];
        kins_steer.from[i] = start[orient[i]];
        kins_steer.to[i] = end[orient[i]];
    }
    kins_steer.n = 2;
    if (kins.debug) {
        fprintf(stderr, "canon kins: steer joint %d %.6f to %.6f, joint %d %.6f to %.6f\n",
                kins_steer.joint[0], kins_steer.from[0], kins_steer.to[0],
                kins_steer.joint[1], kins_steer.from[1], kins_steer.to[1]);
    }
    for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { kins_steer.start[j] = start[j]; }
    // evenly along the move, and closely about the pole
    for (int k = 0; k <= KINS_STEER_SAMPLES; k++) { at.push_back((double)k / KINS_STEER_SAMPLES); }
    if (cap.warp) {
        for (int k = -8; k <= 8; k++) { at.push_back(cap.warp_at + k * cap.warp_width); }
    }
    if (cap.jump) { at.push_back(cap.jump_at); }
    for (int k = -8; k <= 8; k++) { at.push_back(near_at + k * 1e-3 / KINS_STEER_SAMPLES); }
    std::sort(at.begin(), at.end());
    for (double f : at) {
        double steered[EMCMOT_MAX_JOINTS], back[EMCMOT_MAX_JOINTS], want[3], got[3];
        EmcPose p, q;
        KinsSteerLine steer = { line, ctx };

        if (f < 0.0 || f > 1.0) { continue; }
        motion_planning::segmentLinePose(f, &p, &line);
        if (kinematicsUserInverse(ctx, &p, along) != 0) { return false; }
        kins_steer_joints(f, along, steered);
        if (!kins_tool_dir(ctx, along, want) || !kins_tool_dir(ctx, steered, got)) {
            if (kins.debug) { fprintf(stderr, "canon kins: not steered, no tool direction at %.4f\n", f); }
            return false;
        }
        if (acos(fmin(1.0, want[0] * got[0] + want[1] * got[1] + want[2] * got[2])) > limit) {
            if (kins.debug) {
                fprintf(stderr, "canon kins: not steered, the tool %.4f deg off at %.4f\n",
                        acos(fmin(1.0, want[0] * got[0] + want[1] * got[1] + want[2] * got[2])) * 180.0 / M_PI, f);
            }
            return false;
        }
        kins_steer_pose(f, &q, &steer);
        for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { back[j] = steered[j]; }
        if (kinematicsUserInverse(ctx, &q, back) != 0) { return false; }
        for (int i = 0; i < kins_steer.n; i++) {
            if (fabs(back[kins_steer.joint[i]] - steered[kins_steer.joint[i]]) > 1e-6) {
                if (kins.debug) {
                    fprintf(stderr, "canon kins: not steered, joint %d solved at %.6f, steered %.6f, at %.4f\n",
                            kins_steer.joint[i], back[kins_steer.joint[i]], steered[kins_steer.joint[i]], f);
                }
                return false;
            }
        }
    }
    for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { kins.joints[j] = start[j]; }
    kins_steer.on = true;
    kins.memo.valid = false;
    if (kins.debug) { fprintf(stderr, "canon kins: steered through the pole\n"); }
    send(line_number, tag, to);
    kins_steer.on = false;
    kins.memo.valid = false;
    return true;
}

// the stretch of a piece from one angle of the swing to another, where
// the path is as fast per unit of progress as on a plain piece at match
static void kins_warp_set(double from, double to, double match)
{
    kins_warp.on = true;
    kins_warp.from = from;
    kins_warp.to = to;
    kins_warp.most = 1.0 + tan(match) * tan(match);
    kins_warp.stretch = kins_warp.most * (to - from) / (tan(to) - tan(from));
    kins_warp.gain = kins_warp.most / (1.0 + pow(tan(fmax(fabs(from), fabs(to))), 2));
    kins.memo.valid = false;
}

// the pieces of a move that passes, starts or ends beside a pole: its
// cuts up to the swing, the swing by its angle, cut where its own caps
// change and where motion would not find the joints a piece ends on, and
// the cuts after it
static void kins_swing_pieces(KinsStraightSend send, int line_number, const StateTag &tag,
                              const CANON_POSITION &from, const CANON_POSITION &to,
                              const motion_planning::SegmentCap &cap)
{
    const double hair = 1e-6;
    const bool ends = cap.warp_hi > 1.0 - hair;
    const CANON_POSITION top = ends ? to : kins_between(from, to, cap.warp_hi);
    motion_planning::SegmentCap swing;
    std::vector<double> stops;
    int i = 0, halvings = 16;

    if (cap.warp_lo > hair) {
        for (; i < cap.cuts && cap.cut_at[i] < cap.warp_lo - hair; i++) {
            kins_send_piece(send, line_number, tag, kins_between(from, to, cap.cut_at[i]));
        }
        kins_send_piece(send, line_number, tag, kins_between(from, to, cap.warp_lo));
    }
    kins_warp_set(cap.warp_from, cap.warp_to, cap.warp_match);
    stops.push_back(cap.warp_from);
    if (kins_line_plan(top, &swing) && !swing.jump) {
        for (int n = 0; n < swing.cuts; n++) {
            stops.push_back(cap.warp_from + swing.cut_at[n] * (cap.warp_to - cap.warp_from));
        }
    }
    stops.push_back(cap.warp_to);
    for (size_t n = 0; n + 1 < stops.size(); ) {
        const bool last = n + 2 == stops.size();
        const CANON_POSITION next = last ? top
            : kins_between(from, to, cap.warp_at + cap.warp_width * tan(stops[n + 1]));

        kins_warp_set(stops[n], stops[n + 1], cap.warp_match);
        if (halvings > 0 && !kins_piece_lands(next)) {
            stops.insert(stops.begin() + n + 1, 0.5 * (stops[n] + stops[n + 1]));
            halvings--;
            continue;
        }
        send(line_number, tag, next);
        n++;
    }
    kins_warp.on = false;
    kins.memo.valid = false;
    for (; i < cap.cuts; i++) {
        if (cap.cut_at[i] > cap.warp_hi + hair) {
            kins_send_piece(send, line_number, tag, kins_between(from, to, cap.cut_at[i]));
        }
    }
    if (!ends) { kins_send_piece(send, line_number, tag, to); }
}

static void kins_straight_pieces(KinsStraightSend send, bool feed, int line_number, const StateTag &tag,
                                 const CANON_POSITION &to, int depth)
{
    motion_planning::SegmentCap cap;
    double ends[EMCMOT_MAX_JOINTS];
    const double hair = 1e-6;   // a piece shorter than this share is no piece

    if (depth == 0) { kins_pieces_left = KINS_PIECES; }
    kins_feed = feed;
    if (depth < KINS_PIECE_DEPTH && kins_pieces_left > 0 && !refusal.pending && !canon.feed_mode
        && canon.rotary_unlock_for_traverse == -1 && kins_line_plan(to, &cap, ends)) {
        const CANON_POSITION from = canon.endPoint;
        kins_pieces_left--;
        // where the move passes the pole closest; within a degree of it,
        // with no swing seen, the cap's samples stepped over it
        double near_at = -1.0, near_by = 180.0;
        const bool near = kins_pole_near(to, fmax(KINS_NEAR_POLE, khal.pole_limit), &near_at, &near_by);
        const bool unseen = near && near_by < KINS_NEAR_POLE && !cap.jump && !cap.warp
            && near_at > hair && near_at < 1.0 - hair;
        if ((cap.jump || cap.warp || (near && near_by <= khal.pole_limit))
            && kins_steer_through(send, line_number, tag, to, cap, near_at)) {
            return;
        }
        // cut there, so that each piece has the pole at an end
        if (unseen) {
            kins_straight_pieces(send, feed, line_number, tag, kins_between(from, to, near_at), depth + 1);
            kins_straight_pieces(send, feed, line_number, tag, to, depth + 1);
            return;
        }
        if (cap.jump) {
            if (cap.jump_at > hair) {
                kins_straight_pieces(send, feed, line_number, tag, kins_between(from, to, cap.jump_at), depth + 1);
            }
            if (kins_pole_turn(line_number, tag, cap)) {
                kins_straight_pieces(send, feed, line_number, tag, to, depth + 1);
                return;
            }
            if (cap.jump_at > hair) {
                kins_straight_pieces(send, feed, line_number, tag, to, depth + 1);
                return;
            }
        } else if (cap.warp) {
            kins_swing_pieces(send, line_number, tag, from, to, cap);
            return;
        } else {
            for (int i = 0; i < cap.cuts; i++) {
                kins_send_piece(send, line_number, tag, kins_between(from, to, cap.cut_at[i]));
            }
            if (cap.cuts) {
                kins_send_piece(send, line_number, tag, to);
                return;
            }
            // a move motion would end on other joints goes in pieces
            if (!cap.unanswered && !kins_lands(to, ends)) {
                kins_send_piece(send, line_number, tag, kins_between(from, to, 0.5));
                kins_send_piece(send, line_number, tag, to);
                return;
            }
        }
    }
    send(line_number, tag, to);
}

// whether a move about to be sent is dropped: the one refused, or one
// after it, which would start from where the refused one began, until
// task has taken the refusal
static bool kins_dropped(int line_number)
{
    if (!refusal.pending) { return false; }
    if (refusal.line < 0) { refusal.line = line_number; }
    return true;
}

int CANON_MOVE_REFUSED(char *message, size_t messagesize)
{
    const KinsTravel &t = refusal.travel;
    const char *limit = t.side > 0 ? "MAX_LIMIT" : "MIN_LIMIT";
    char move[32] = "the move";

    if (!refusal.pending) { return 0; }
    if (refusal.line > 0) { snprintf(move, sizeof(move), "the move on line %d", refusal.line); }
    if (t.at > 1.0 - 1e-9) {
        snprintf(message, messagesize, "%s would end with joint %d past its limit, at %.4f against %s %.4f",
                 move, t.joint, t.pos, limit, t.limit);
    } else {
        snprintf(message, messagesize, "%s would take joint %d past its limit, to %.4f against %s %.4f, %.0f%% of the way along",
                 move, t.joint, t.pos, limit, t.limit, 100.0 * t.at);
    }
    refusal.pending = false;
    // the move may be asked for again, under other limits by then
    kins.memo.valid = false;
    return 1;
}

/**
 * Get the limiting acceleration for a displacement from the current position to the given position.
 * returns a single acceleration that is the minimum of all axis accelerations.
 */
static AccelData getStraightAcceleration(double x, double y, double z,
                               double a, double b, double c,
                               double u, double v, double w)
{
    StraightSpan span = getStraightSpan(x, y, z, a, b, c, u, v, w);
    AccelData out;

    out.acc = 0.0; // if a move to nowhere
    out.tmax = 0.0;
    out.dtot = span.length;

/*  According to NIST IR6556 Section 2.1.2.5 Paragraph A
    a combnation move is handled like a linear move, except
    that the angular axes are allowed sufficient time to
    complete their motion coordinated with the motion of
    the linear axes.
*/
    for (int n = 0; n < 9; n++) {
        if (span.d[n]) {
            out.tmax = std::max(out.tmax, span.d[n] / FROM_EXT_AX(n, emcAxisGetMaxAcceleration(n)));
        }
    }
    if (out.tmax > 0.0) {
        out.acc = out.dtot / out.tmax * (kins_warp.on ? kins_warp.gain : 1.0);
    }
    // and what the joints allow, through the kinematics
    {
        double kvel, kacc;
        if (out.acc > 0.0 && kins_straight_cap(x, y, z, a, b, c, u, v, w, &kvel, &kacc)
            && fromExtVel(kacc) < out.acc) {
            out.acc = fromExtVel(kacc);
        }
    }
    if(debug_velacc)
        printf("cartesian %d ang %d acc %g\n", canon.cartesian_move, canon.angular_move, out.acc);
    return out;
}

static AccelData getStraightAcceleration(const CANON_POSITION& pos)
{

    return getStraightAcceleration(pos.x,
            pos.y,
            pos.z,
            pos.a,
            pos.b,
            pos.c,
            pos.u,
            pos.v,
            pos.w);
}

static VelData getStraightVelocity(double x, double y, double z,
			   double a, double b, double c,
                           double u, double v, double w)
{
    StraightSpan span = getStraightSpan(x, y, z, a, b, c, u, v, w);
    VelData out;

    out.tmax = 0;
    out.dtot = span.length;
    for (int n = 0; n < 9; n++) {
        if (span.d[n]) {
            out.tmax = std::max(out.tmax, fabs(span.d[n] / FROM_EXT_AX(n, emcAxisGetMaxVelocity(n))));
        }
    }

/* If we get a move to nowhere (!canon.cartesian_move && !canon.angular_move)
   we might as well go there at the canon.linearFeedRate...
*/
    if (out.tmax > 0.0) {
        out.vel = out.dtot / out.tmax * (kins_warp.on ? kins_warp.gain : 1.0);
    } else if (!canon.cartesian_move && canon.angular_move) {
        out.vel = canon.angularFeedRate;
    } else {
        out.vel = canon.linearFeedRate;
    }
    // and what the joints allow, through the kinematics
    {
        double kvel, kacc;
        if (out.vel > 0.0 && kins_straight_cap(x, y, z, a, b, c, u, v, w, &kvel, &kacc)
            && fromExtVel(kvel) < out.vel) {
            out.vel = fromExtVel(kvel);
        }
    }
    if(debug_velacc)
        printf("cartesian %d ang %d vel %g\n", canon.cartesian_move, canon.angular_move, out.vel);
    return out;
}

static VelData getStraightVelocity(const CANON_POSITION& pos)
{

    return getStraightVelocity(pos.x,
            pos.y,
            pos.z,
            pos.a,
            pos.b,
            pos.c,
            pos.u,
            pos.v,
            pos.w);
}

#include <vector>
struct pt {
    double x, y, z, a, b, c, u, v, w;
    int line_no;
    StateTag tag;
};

static std::vector<struct pt> chained_points;

static void drop_segments(void) {
    chained_points.clear();
}

// one straight feed, to the end of a piece or of the chain
static void feed_piece(int line_no, const StateTag &tag, const CANON_POSITION &to)
{
    double x = to.x, y = to.y, z = to.z;
    double a = to.a, b = to.b, c = to.c;
    double u = to.u, v = to.v, w = to.w;

    VelData linedata = getStraightVelocity(x, y, z, a, b, c, u, v, w);
    if (kins_dropped(line_no)) {
        return;
    }
    double jerk = getStraightJerk(x, y, z, a, b, c, u, v, w);
    double vel = linedata.vel;
    // the feed is the path's: a piece run by the angle of a swing may
    // go faster along its own progress for it
    const double gain = kins_warp.on ? kins_warp.gain : 1.0;

    if (canon.cartesian_move && !canon.angular_move) {
        if (vel > canon.linearFeedRate * gain) {
            vel = canon.linearFeedRate * gain;
        }
    } else if (!canon.cartesian_move && canon.angular_move) {
        if (vel > canon.angularFeedRate * gain) {
            vel = canon.angularFeedRate * gain;
        }
    } else if (canon.cartesian_move && canon.angular_move) {
        if (vel > canon.linearFeedRate * gain) {
            vel = canon.linearFeedRate * gain;
        }
    }


    auto linearMoveMsg = std::make_unique<EMC_TRAJ_LINEAR_MOVE>();
    linearMoveMsg->feed_mode = canon.feed_mode;

    // now x, y, z, and b are in absolute mm or degree units
    linearMoveMsg->end.tran.x = TO_EXT_LEN(x);
    linearMoveMsg->end.tran.y = TO_EXT_LEN(y);
    linearMoveMsg->end.tran.z = TO_EXT_LEN(z);

    linearMoveMsg->end.u = TO_EXT_AX(AXIS_U, u);
    linearMoveMsg->end.v = TO_EXT_AX(AXIS_V, v);
    linearMoveMsg->end.w = TO_EXT_AX(AXIS_W, w);

    // fill in the orientation
    linearMoveMsg->end.a = TO_EXT_AX(AXIS_A, a);
    linearMoveMsg->end.b = TO_EXT_AX(AXIS_B, b);
    linearMoveMsg->end.c = TO_EXT_AX(AXIS_C, c);

    linearMoveMsg->vel = toExtVel(vel);
    linearMoveMsg->ini_maxvel = toExtVel(linedata.vel);
    AccelData lineaccdata = getStraightAcceleration(x, y, z, a, b, c, u, v, w);
    double acc = lineaccdata.acc;
    linearMoveMsg->ini_maxjerk = toExtVel(jerk);
    linearMoveMsg->acc = toExtAcc(acc);
    toMotionLength(*linearMoveMsg, getStraightSpan(x, y, z, a, b, c, u, v, w));
    kins_warp_msg(*linearMoveMsg);
    kins_steer_msg(*linearMoveMsg);

    linearMoveMsg->type = EMC_MOTION_TYPE_FEED;
    linearMoveMsg->indexer_jnum = -1;
    if ((vel && acc) || canon.spindle[canon.spindle_num].synched) {
        interp_list.set_line_number(line_no);
        tag_and_send(std::move(linearMoveMsg), tag);
    }
    canonUpdateEndPoint(x, y, z, a, b, c, u, v, w);
}

static void flush_segments(void) {
    if(chained_points.empty()) return;

    struct pt pos = chained_points.back();

#ifdef SHOW_JOINED_SEGMENTS
    for(unsigned int i=0; i != chained_points.size(); i++) { printf("."); }
    printf("\n");
#endif

    drop_segments();
    kins_straight_pieces(feed_piece, true, pos.line_no, pos.tag,
                         CANON_POSITION(pos.x, pos.y, pos.z, pos.a, pos.b, pos.c, pos.u, pos.v, pos.w), 0);
}

static void get_last_pos(double &lx, double &ly, double &lz) {
    if(chained_points.empty()) {
        lx = canon.endPoint.x;
        ly = canon.endPoint.y;
        lz = canon.endPoint.z;
    } else {
        struct pt &pos = chained_points.back();
        lx = pos.x;
        ly = pos.y;
        lz = pos.z;
    }
}

static bool
linkable(double x, double y, double z, 
         double a, double b, double c, 
         double u, double v, double w) {
    struct pt &pos = chained_points.back();
    if(canon.motionMode != CANON_CONTINUOUS || canon.naivecamTolerance == 0)
        return false;
    //FIXME make this length controlled elsewhere?
    if(chained_points.size() > 100) return false;

    //If ABCUVW motion, then the tangent calculation fails?
    // TODO is there a fundamental reason that we can't handle 9D motion here?
    if(a != pos.a) return false;
    if(b != pos.b) return false;
    if(c != pos.c) return false;
    if(u != pos.u) return false;
    if(v != pos.v) return false;
    if(w != pos.w) return false;

    if(x==canon.endPoint.x && y==canon.endPoint.y && z==canon.endPoint.z) return false;
    
    for(std::vector<struct pt>::iterator it = chained_points.begin();
            it != chained_points.end(); ++it) {
        PM_CARTESIAN M(x-canon.endPoint.x, y-canon.endPoint.y, z-canon.endPoint.z),
                     B(canon.endPoint.x, canon.endPoint.y, canon.endPoint.z),
                     P(it->x, it->y, it->z);
        double t0 = dot(M, P-B) / dot(M, M);
        if(t0 < 0) t0 = 0;
        if(t0 > 1) t0 = 1;

        double D = mag(P - (B + t0 * M));
        if(D > canon.naivecamTolerance) return false;
    }
    return true;
}

static void
see_segment(int line_number,
	    const StateTag& tag,
	    double x, double y, double z, 
            double a, double b, double c,
            double u, double v, double w) {
    bool changed_abc = (a != canon.endPoint.a)
        || (b != canon.endPoint.b)
        || (c != canon.endPoint.c);

    bool changed_uvw = (u != canon.endPoint.u)
        || (v != canon.endPoint.v)
        || (w != canon.endPoint.w);

    if(!chained_points.empty() && !linkable(x, y, z, a, b, c, u, v, w)) {
        flush_segments();
    }
    pt pos = {x, y, z, a, b, c, u, v, w, line_number, tag};
    chained_points.push_back(pos);
    if(changed_abc || changed_uvw) {
        flush_segments();
    }
}

void FINISH() {
    flush_segments();
}

void ON_RESET() {
    drop_segments();
    refusal.pending = false;
}

void SELECT_KINS_TYPE(int switchkins_type)
{
    flush_segments();

    // the segments from here on run under it
    kins.type = switchkins_type;
    kins.memo.valid = false;

    auto selectKinsMsg = std::make_unique<EMC_TRAJ_SELECT_KINS>();

    selectKinsMsg->switchkins_type = switchkins_type;

    interp_list.append(std::move(selectKinsMsg));
}


CanonConfig_t& get_canon(){
    return canon;
}

void generate_fast_move(double x, double y, double z,
                              double a, double b, double c,
                              double u, double v, double w)
{
	auto linearMoveMsg = std::make_unique<EMC_TRAJ_LINEAR_MOVE>();
	linearMoveMsg->feed_mode = canon.feed_mode;;

    flush_segments();
    VelData veldata = getStraightVelocity(x, y, z, a, b, c, u, v, w);
    AccelData accdata = getStraightAcceleration(x, y, z, a, b, c, u, v, w);
    double jerk = getStraightJerk(x, y, z, a, b, c, u, v, w);
    double vel = veldata.vel;
    double acc = accdata.acc;

    linearMoveMsg->end = to_ext_pose(x, y, z, a, b, c, u, v, w);

    linearMoveMsg->vel = linearMoveMsg->ini_maxvel = toExtVel(vel);
    linearMoveMsg->acc = toExtAcc(acc);
    linearMoveMsg->ini_maxjerk = toExtVel(jerk);
    toMotionLength(*linearMoveMsg, getStraightSpan(x, y, z, a, b, c, u, v, w));

    linearMoveMsg->type = EMC_MOTION_TYPE_FEED;
    linearMoveMsg->feed_mode = 0;
    linearMoveMsg->indexer_jnum = -1;
    int old_feed_mode = canon.feed_mode;
	if(canon.feed_mode)
	    STOP_SPEED_FEED_SYNCH();

	if(vel && acc)
		interp_list.append(std::move(linearMoveMsg));

	if(old_feed_mode)
	    START_SPEED_FEED_SYNCH(0, canon.linearFeedRate, 1);

    canonUpdateEndPoint(x, y, z, a, b, c, u, v, w);
}

static void joint_move(int line_number, const double *joints, int have_joints,
                       double x, double y, double z,
                       double a, double b, double c,
                       double u, double v, double w,
                       double seconds)
{
    auto msg = std::make_unique<EMC_TRAJ_JOINT_MOVE>();

    flush_segments();
    if (kins_dropped(line_number)) { return; }
    from_prog(x,y,z,a,b,c,u,v,w);
    rotate_and_offset_pos(x,y,z,a,b,c,u,v,w);

    msg->end = to_ext_pose(x, y, z, a, b, c, u, v, w);
    msg->have_joints = have_joints ? 1 : 0;
    for (int i = 0; i < EMCMOT_MAX_JOINTS; i++) {
        msg->joints[i] = (have_joints && joints) ? joints[i] : 0.0;
    }
    msg->seconds = seconds;
    interp_list.set_line_number(line_number);
    tag_and_send(std::move(msg), _tag);
    // the joints the move ends on are known: the next segment starts from
    // them, not from a solution of the pose the inverse picks
    if (have_joints && joints) {
        for (int i = 0; i < EMCMOT_MAX_JOINTS; i++) { kins.joints[i] = joints[i]; }
        kins.memo.valid = false;
    }

    canonUpdateEndPoint(x, y, z, a, b, c, u, v, w);
}

void JOINT_TRAVERSE(int line_number, const double *joints, int have_joints,
                    double x, double y, double z,
                    double a, double b, double c,
                    double u, double v, double w)
{
    joint_move(line_number, joints, have_joints, x, y, z, a, b, c, u, v, w, 0.0);
}

void JOINT_FEED(int line_number, const double *joints, int have_joints,
                double x, double y, double z,
                double a, double b, double c,
                double u, double v, double w,
                double seconds)
{
    joint_move(line_number, joints, have_joints, x, y, z, a, b, c, u, v, w, seconds);
}

void KINS_TYPE_TRAVERSE(int line_number, int ktype,
                        const EmcPose &start, const EmcPose &end,
                        const double *joints,
                        double x, double y, double z,
                        double a, double b, double c,
                        double u, double v, double w)
{
    auto msg = std::make_unique<EMC_TRAJ_JOINT_MOVE>();
    const double from[9] = {start.tran.x, start.tran.y, start.tran.z,
                            start.a, start.b, start.c, start.u, start.v, start.w};
    const double to[9] = {end.tran.x, end.tran.y, end.tran.z,
                          end.a, end.b, end.c, end.u, end.v, end.w};
    double f[9], e[9];

    flush_segments();
    if (kins_dropped(line_number)) { return; }
    for (int n = 0; n < 9; n++) {
        f[n] = FROM_EXT_AX(n, from[n]);
        e[n] = FROM_EXT_AX(n, to[n]);
    }

    // the line as type ktype would plan it in force: measured, limited by
    // the axes and capped through its kinematics from where it starts,
    // which is not canon.endPoint, a point on the type in force
    CANON_POSITION here = canon.endPoint;
    int type = kins.type;
    canon.endPoint = CANON_POSITION(f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8]);
    kins.type = ktype;
    kins.memo.valid = false;
    StraightSpan span = getStraightSpan(e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7], e[8]);
    VelData veldata = getStraightVelocity(e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7], e[8]);
    AccelData accdata = getStraightAcceleration(e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7], e[8]);
    msg->path_length = axisKindsMeasuredAngular(kinds, span.measured) ?
        TO_EXT_ANG(span.length) : TO_EXT_LEN(span.length);
    msg->vel = toExtVel(veldata.vel);
    msg->acc = toExtAcc(accdata.acc);
    canon.endPoint = here;
    kins.type = type;
    kins.memo.valid = false;
    if (kins_dropped(line_number)) { return; }

    from_prog(x,y,z,a,b,c,u,v,w);
    rotate_and_offset_pos(x,y,z,a,b,c,u,v,w);
    msg->end = to_ext_pose(x, y, z, a, b, c, u, v, w);
    msg->have_joints = 1;
    for (int i = 0; i < EMCMOT_MAX_JOINTS; i++) { msg->joints[i] = joints[i]; }
    msg->path_type = ktype;
    msg->path_start = start;
    msg->path_end = end;
    // a line of no length, nothing to turn, is no move, as a straight
    // traverse of no length is none
    if (msg->path_length > 0.0) {
        interp_list.set_line_number(line_number);
        tag_and_send(std::move(msg), _tag);
    }

    canonUpdateEndPoint(x, y, z, a, b, c, u, v, w);
}

void generate_move(double vel,double x, double y, double z,
                              double a, double b, double c,
                              double u, double v, double w)
{
	auto linearMoveMsg = std::make_unique<EMC_TRAJ_LINEAR_MOVE>();
	 linearMoveMsg->feed_mode = canon.feed_mode;
	flush_segments();

    AccelData accdata = getStraightAcceleration(x, y, z, a, b, c, u, v, w);
    double jerk = getStraightJerk(x, y, z, a, b, c, u, v, w);
    double acc = accdata.acc;

    linearMoveMsg->end = to_ext_pose(x, y, z, a, b, c, u, v, w);

    linearMoveMsg->vel = linearMoveMsg->ini_maxvel = toExtVel(vel);
    linearMoveMsg->acc = toExtAcc(acc);
    linearMoveMsg->ini_maxjerk = toExtVel(jerk);
    toMotionLength(*linearMoveMsg, getStraightSpan(x, y, z, a, b, c, u, v, w));
    linearMoveMsg->type = EMC_MOTION_TYPE_FEED;
    linearMoveMsg->feed_mode = 0;
    linearMoveMsg->indexer_jnum = -1;
    //if(vel && acc)
    //    interp_list.append(linearMoveMsg);
    int old_feed_mode = canon.feed_mode;
	if(canon.feed_mode)
	    STOP_SPEED_FEED_SYNCH();

	if(vel && acc)
		interp_list.append(std::move(linearMoveMsg));

	if(old_feed_mode)
	    START_SPEED_FEED_SYNCH(0, canon.linearFeedRate, 1);
    canonUpdateEndPoint(x, y, z, a, b, c, u, v, w);
}


// one straight traverse, to the end of a piece or of the move
static void traverse_piece(int line_number, const StateTag &tag, const CANON_POSITION &to)
{
    double x = to.x, y = to.y, z = to.z;
    double a = to.a, b = to.b, c = to.c;
    double u = to.u, v = to.v, w = to.w;
    double vel, acc;

    auto linearMoveMsg = std::make_unique<EMC_TRAJ_LINEAR_MOVE>();

    linearMoveMsg->feed_mode = 0;
    if (canon.rotary_unlock_for_traverse != -1)
        linearMoveMsg->type = EMC_MOTION_TYPE_INDEXROTARY;
    else
        linearMoveMsg->type = EMC_MOTION_TYPE_TRAVERSE;

    VelData veldata = getStraightVelocity(x, y, z, a, b, c, u, v, w);
    AccelData accdata = getStraightAcceleration(x, y, z, a, b, c, u, v, w);
    double jerk = getStraightJerk(x, y, z, a, b, c, u, v, w);
    if (kins_dropped(line_number)) { return; }

    vel = veldata.vel;
    acc = accdata.acc;

    linearMoveMsg->end = to_ext_pose(x,y,z,a,b,c,u,v,w);
    linearMoveMsg->vel = linearMoveMsg->ini_maxvel = toExtVel(vel);
    linearMoveMsg->acc = toExtAcc(acc);
    linearMoveMsg->ini_maxjerk = toExtVel(jerk);
    toMotionLength(*linearMoveMsg, getStraightSpan(x, y, z, a, b, c, u, v, w));
    kins_warp_msg(*linearMoveMsg);
    kins_steer_msg(*linearMoveMsg);
    linearMoveMsg->indexer_jnum = canon.rotary_unlock_for_traverse;

    int old_feed_mode = canon.feed_mode;
    if(canon.feed_mode)
	STOP_SPEED_FEED_SYNCH();

    if(vel && acc)  {
        interp_list.set_line_number(line_number);
        tag_and_send(std::move(linearMoveMsg), tag);
    }

    if(old_feed_mode)
	START_SPEED_FEED_SYNCH(canon.spindle_num, canon.linearFeedRate, 1);

    canonUpdateEndPoint(x, y, z, a, b, c, u, v, w);
}

void STRAIGHT_TRAVERSE(int line_number,
                       double x, double y, double z,
		               double a, double b, double c,
                       double u, double v, double w)
{
    flush_segments();
    from_prog(x,y,z,a,b,c,u,v,w);
    rotate_and_offset_pos(x,y,z,a,b,c,u,v,w);
    kins_straight_pieces(traverse_piece, false, line_number, _tag, CANON_POSITION(x, y, z, a, b, c, u, v, w), 0);
}

void STRAIGHT_FEED(int line_number, double x, double y, double z, double a, double b, double c, double u, double v, double w)
{
    //EMC_TRAJ_LINEAR_MOVE linearMoveMsg;
    //linearMoveMsg.feed_mode = canon.feed_mode;

    from_prog(x,y,z,a,b,c,u,v,w);
    rotate_and_offset_pos(x,y,z,a,b,c,u,v,w);
    see_segment(line_number, _tag, x, y, z, a, b, c, u, v, w);
}


void RIGID_TAP(int line_number, double x, double y, double z, double scale)
{
    double ini_maxvel,acc;
    auto rigidTapMsg = std::make_unique<EMC_TRAJ_RIGID_TAP>();
    double unused=0;

    from_prog(x,y,z,unused,unused,unused,unused,unused,unused);
    rotate_and_offset_pos(x,y,z,unused,unused,unused,unused,unused,unused);

    // the segments before it first, so that the tap is read from where it
    // starts
    flush_segments();

    VelData veldata = getStraightVelocity(x, y, z, 
                              canon.endPoint.a, canon.endPoint.b, canon.endPoint.c, 
                              canon.endPoint.u, canon.endPoint.v, canon.endPoint.w);
    ini_maxvel = veldata.vel;
    
    AccelData accdata = getStraightAcceleration(x, y, z, 
                                  canon.endPoint.a, canon.endPoint.b, canon.endPoint.c,
                                  canon.endPoint.u, canon.endPoint.v, canon.endPoint.w);
    acc = accdata.acc;
    
    rigidTapMsg->pos = to_ext_pose(x,y,z,
                                 canon.endPoint.a, canon.endPoint.b, canon.endPoint.c,
                                 canon.endPoint.u, canon.endPoint.v, canon.endPoint.w);

    double jerk = getStraightJerk(x, y, z,
                                canon.endPoint.a, canon.endPoint.b, canon.endPoint.c,
                                canon.endPoint.u, canon.endPoint.v, canon.endPoint.w);

    rigidTapMsg->vel = toExtVel(ini_maxvel);
    rigidTapMsg->ini_maxvel = toExtVel(ini_maxvel);
    rigidTapMsg->ini_maxjerk = toExtVel(jerk);
    rigidTapMsg->acc = toExtAcc(acc);
    rigidTapMsg->scale = scale;
    if (kins_dropped(line_number)) { return; }

    if(ini_maxvel && acc)  {
        interp_list.set_line_number(line_number);
        interp_list.append(std::move(rigidTapMsg));
    }

    // don't move the endpoint because after this move, we are back where we started
}


/*
  STRAIGHT_PROBE is exactly the same as STRAIGHT_FEED, except that it
  uses a probe message instead of a linear move message.
*/

void STRAIGHT_PROBE(int line_number,
                    double x, double y, double z, 
                    double a, double b, double c,
                    double u, double v, double w,
                    unsigned char probe_type)
{
    double ini_maxvel, vel, acc;
    auto probeMsg = std::make_unique<EMC_TRAJ_PROBE>();

    from_prog(x,y,z,a,b,c,u,v,w);
    rotate_and_offset_pos(x,y,z,a,b,c,u,v,w);

    flush_segments();

    VelData veldata = getStraightVelocity(x, y, z, a, b, c, u, v, w);
    ini_maxvel = vel = veldata.vel;
    double jerk = getStraightJerk(x, y, z, a, b, c, u, v, w);

    if (canon.cartesian_move && !canon.angular_move) {
	if (vel > canon.linearFeedRate) {
	    vel = canon.linearFeedRate;
	}
    } else if (!canon.cartesian_move && canon.angular_move) {
	if (vel > canon.angularFeedRate) {
	    vel = canon.angularFeedRate;
	}
    } else if (canon.cartesian_move && canon.angular_move) {
	if (vel > canon.linearFeedRate) {
	    vel = canon.linearFeedRate;
	}
    }

    AccelData accdata = getStraightAcceleration(x, y, z, a, b, c, u, v, w);
    acc = accdata.acc;
    if (kins_dropped(line_number)) { return; }

    probeMsg->vel = toExtVel(vel);
    probeMsg->ini_maxvel = toExtVel(ini_maxvel);
    probeMsg->acc = toExtAcc(acc);
    probeMsg->ini_maxjerk = toExtVel(jerk);
    toMotionLength(*probeMsg, getStraightSpan(x, y, z, a, b, c, u, v, w));

    probeMsg->type = EMC_MOTION_TYPE_PROBING;
    probeMsg->probe_type = probe_type;

    probeMsg->pos = to_ext_pose(x,y,z,a,b,c,u,v,w);

    if(vel && acc)  {
        interp_list.set_line_number(line_number);
        interp_list.append(std::move(probeMsg));
    }
    canonUpdateEndPoint(x, y, z, a, b, c, u, v, w);
}

/* Machining Attributes */

void SET_MOTION_CONTROL_MODE(CANON_MOTION_MODE mode, double tolerance,
                             int planner_type, double scurve_peak_scale)
{
    auto setTermCondMsg = std::make_unique<EMC_TRAJ_SET_TERM_COND>();

    flush_segments();

    canon.motionMode = mode;
    canon.motionTolerance =  FROM_PROG_LEN(tolerance);

    /* G64_R_PLANNER: carry the optional planner mode (from a G64 R word) on the
     * same queued message so it is applied at this exact point in program order.
     * Sentinels (<0) mean "unchanged" and are ignored by task. */
    setTermCondMsg->planner_type = planner_type;
    setTermCondMsg->scurve_peak_scale = scurve_peak_scale;

    switch (mode) {
    case CANON_CONTINUOUS:
        setTermCondMsg->cond = EMC_TRAJ_TERM_COND_BLEND;
        setTermCondMsg->tolerance = TO_EXT_LEN(canon.motionTolerance);
        break;
    case CANON_EXACT_PATH:
        setTermCondMsg->cond = EMC_TRAJ_TERM_COND_EXACT;
        break;

    case CANON_EXACT_STOP:
    default:
        setTermCondMsg->cond = EMC_TRAJ_TERM_COND_STOP;
        break;
    }

    interp_list.append(std::move(setTermCondMsg));
}

void SET_NAIVECAM_TOLERANCE(double tolerance)
{
    canon.naivecamTolerance =  FROM_PROG_LEN(tolerance);
}

void SELECT_PLANE(CANON_PLANE in_plane)
{
    canon.activePlane = in_plane;
}

void SET_CUTTER_RADIUS_COMPENSATION(double /*radius*/)
{
    // nothing need be done here
}

void START_CUTTER_RADIUS_COMPENSATION(int /*side*/)
{
    // nothing need be done here
}

void STOP_CUTTER_RADIUS_COMPENSATION()
{
    // nothing need be done here
}



void START_SPEED_FEED_SYNCH(int spindle, double feed_per_revolution, bool velocity_mode, double angle_degrees)
{
    flush_segments();
    auto spindleSyncMsg = std::make_unique<EMC_TRAJ_SET_SPINDLESYNC>();
    spindleSyncMsg->spindle = spindle;
    spindleSyncMsg->feed_per_revolution = TO_EXT_LEN(FROM_PROG_LEN(feed_per_revolution));
    spindleSyncMsg->velocity_mode = velocity_mode;
    spindleSyncMsg->angular_offset_degrees = angle_degrees;
    interp_list.append(std::move(spindleSyncMsg));
    canon.spindle[spindle].synched = 1;
}

void STOP_SPEED_FEED_SYNCH()
{
    START_SPEED_FEED_SYNCH(0, 0, false);
    canon.spindle[canon.spindle_num].synched = 0;
}

/* Machining Functions */
static double chord_deviation(double sx, double sy, double ex, double ey, double cx, double cy, int rotation, double &mx, double &my) {
    double th1 = atan2(sy-cy, sx-cx),
           th2 = atan2(ey-cy, ex-cx),
           r = hypot(sy-cy, sx-cx),
           dth = th2 - th1;

    if(rotation < 0) {
        if(dth >= -1e-5) th2 -= 2*M_PI;
        // in the edge case where atan2 gives you -pi and pi, a second iteration is needed
        // to get these in the right order
        dth = th2 - th1;
        if(dth >= -1e-5) th2 -= 2*M_PI;
    } else {
        if(dth <= 1e-5) th2 += 2*M_PI;
        dth = th2 - th1;
        if(dth <= 1e-5) th2 += 2*M_PI;
    }

    double included = fabs(th2 - th1);
    double mid = (th2 + th1) / 2;
    mx = cx + r * cos(mid);
    my = cy + r * sin(mid);
    double dev = r * (1 - cos(included/2));
    return dev;
}

/* Spline and NURBS additional functions; */

static void unit(double *x, double *y) {
    double h = hypot(*x, *y);
    if(h != 0) { *x/=h; *y/=h; }
}


static void
arc(int lineno, double x0, double y0, double x1, double y1, double dx,
    double dy)
{

	double small = 0.000001;
	double x = x1 - x0, y = y1 - y0;
	double den = 2 * (y * dx - x * dy);
	CANON_POSITION p = unoffset_and_unrotate_pos(canon.endPoint);
	to_prog(p);
	if (fabs(den) > small) {
		double r = -(x * x + y * y) / den;
		double i = dy * r, j = -dx * r;
		double cx = x0 + i, cy = y0 + j;

		if (canon.activePlane == CANON_PLANE::XY) {
			ARC_FEED(lineno, x1, y1, cx, cy, r < 0 ? 1 : -1,
				 p.z, p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::YZ) {
			ARC_FEED(lineno, x1, y1, cx, cy, r < 0 ? 1 : -1,
				 p.x, p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::XZ) {
			ARC_FEED(lineno, x1, y1, cx, cy, r < 0 ? 1 : -1,
				 p.y, p.a, p.b, p.c, p.u, p.v, p.w);
		}
	} else {
		if (canon.activePlane == CANON_PLANE::XY) {
			STRAIGHT_FEED(lineno, x1, y1, p.z, p.a, p.b, p.c,
				      p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::YZ) {
			STRAIGHT_FEED(lineno, p.x, x1, y1, p.a, p.b, p.c,
				      p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::XZ) {
			STRAIGHT_FEED(lineno, y1, p.y, x1, p.a, p.b, p.c,
				      p.u, p.v, p.w);
		}
	}
}

static int
biarc(int lineno, double p0x, double p0y, double tsx, double tsy,
      double p4x, double p4y, double tex, double tey, double r = 1.0)
{
	unit(&tsx, &tsy);
	unit(&tex, &tey);

	double vx = p0x - p4x;	// Distanz x
	double vy = p0y - p4y;	// Distanz y
	double c = vx * vx + vy * vy;	// Distnaz r^2
	double b = 2 * (vx * (r * tsx + tex) + vy * (r * tsy + tey));
	double a = 2 * r * (tsx * tex + tsy * tey - 1);

	double discr = b * b - 4 * a * c;
	if (discr < 0) {
		return 0;
	}

	double disq = sqrt(discr);
	double beta1 = (-b - disq) / 2 / a;
	double beta2 = (-b + disq) / 2 / a;
	if (beta1 > 0 && beta2 > 0) {
		return 0;
	}

	double beta = std::max(beta1, beta2);
	double aa = 1, bb = 0, cc;
	cc = aa / bb;		//cc=inf
	//if(beta1 == cc || beta2 == cc) { // original Lo Valvo
	if (beta1 == cc || beta2 == cc || beta > (1 / CART_FUZZ)) {	// "beta > 1e8" added by jjf (without this condition "Ruota_dentata #101.ngc" is not working! beta=1e14)
		CANON_POSITION p =
		    unoffset_and_unrotate_pos(canon.endPoint);
		to_prog(p);
		STRAIGHT_FEED(lineno, p4x, p4y, p.z, p.a, p.b, p.c, p.u,
			      p.v, p.w);
	} else {
		double alpha = beta * r;
		double ab = alpha + beta;
		double p1x = p0x + alpha * tsx, p1y = p0y + alpha * tsy,
		    p3x = p4x - beta * tex, p3y = p4y - beta * tey,
		    p2x = (p1x * beta + p3x * alpha) / ab,
		    p2y = (p1y * beta + p3y * alpha) / ab;
		double tmx = p3x - p2x, tmy = p3y - p2y;
		unit(&tmx, &tmy);
		arc(lineno, p0x, p0y, p2x, p2y, tsx, tsy);
		arc(lineno, p2x, p2y, p4x, p4y, tmx, tmy);
	}
	return 1;
}

/* Canon calls */

//-----------------------------------------------------------------------------------------------------------------------------------------
void NURBS_G5_FEED(int lineno,
		   const std::vector<NURBS_CONTROL_POINT>& nurbs_control_points,
		   unsigned int nurbs_order,
		   CANON_PLANE /*plane*/)
{
	flush_segments();

	unsigned int n = nurbs_control_points.size() - 1;
	double umax = n - nurbs_order + 2;
	unsigned int div = nurbs_control_points.size() * 4;

	std::vector<unsigned int> knot_vector =
	    nurbs_G5_knot_vector_creator(n, nurbs_order);
	NURBS_PLANE_POINT P0, P0T, P1, P1T;

	P0 = nurbs_G5_point(0, nurbs_order, nurbs_control_points,
			    knot_vector);
	P0T =
	    nurbs_G5_tangent(0, nurbs_order, nurbs_control_points,
			     knot_vector);

	for (unsigned int i = 1; i <= div; i++) {
		double u = umax * i / div;
		P1 = nurbs_G5_point(u, nurbs_order, nurbs_control_points,
				    knot_vector);
		P1T =
		    nurbs_G5_tangent(u, nurbs_order, nurbs_control_points,
				     knot_vector);
		biarc(lineno, P0.NURBS_X, P0.NURBS_Y, P0T.NURBS_X, P0T.NURBS_Y, P1.NURBS_X, P1.NURBS_Y, P1T.NURBS_X, P1T.NURBS_Y);	// G5
		P0 = P1;
		P0T = P1T;
	}
	knot_vector.clear();
}

// G6.2 Q_option=3=NICL Interpolazione NURBS con movimento lineare
// G6.2 Q_option=3=NICL NURBS interpolation with linear motion
//-----------------------------------------------------------------------------------------------------------------------------------------
void NURBS_FEED_G6_2_WITH_LINEAR_MOTION(int lineno,
					const std::vector<NURBS_G6_CONTROL_POINT>& nurbs_control_points,
					const std::vector<double>& knot_vector,
					unsigned int k, double feedrate)
{
	flush_segments();
	unsigned int n = nurbs_control_points.size() - 1 - k;
	std::vector<double> span_knot_vector =
	    nurbs_interval_span_knot_vector_creator(n, k, knot_vector);
	std::vector<double> lenght_vector =
	    nurbs_lenght_vector_creator(k, nurbs_control_points,
					knot_vector, span_knot_vector);
	std::vector<double> Du_span_knot_vector =
	    nurbs_Du_span_knot_vector_creator(k, nurbs_control_points,
					      knot_vector,
					      span_knot_vector);
	std::vector<double> nurbs_costant =
	    nurbs_costant_crator(span_knot_vector, lenght_vector,
				 Du_span_knot_vector);
	NURBS_PLANE_POINT P1, P1x;
	double dl, T, ltot, u_l, alf;
	int alf1;

	T = 0.1;		// Tempo di CAMPIONAMENTO (multiplo)
	alf = (0.1 * 60 / (T * feedrate));
	alf1 = (int) alf;
	if (alf1 == 0) {
		alf1 = 1;
	}
	if (feedrate >= 1500) {
		feedrate = feedrate / 10;
	}
	dl = alf1 * (feedrate * T / 60);
	ltot =
	    nurbs_lenght_tot((lenght_vector.size() - 1), span_knot_vector,
			     lenght_vector);

	CANON_POSITION p = unoffset_and_unrotate_pos(canon.endPoint);	// hier steht z falsch drin
	to_prog(p);
	std::vector < std::vector < double >>A6;	// array
	A6 = nurbs_G6_Nmix_creator(knot_vector[0], k, n + 1, knot_vector);
	P1 = nurbs_G6_pointx(knot_vector[0], k, nurbs_control_points,
			     knot_vector, A6);
	if (canon.activePlane == CANON_PLANE::XY) {
		STRAIGHT_FEED(lineno, P1.NURBS_X, P1.NURBS_Y, p.z, p.a,
			      p.b, p.c, p.u, p.v, p.w);
	}
	if (canon.activePlane == CANON_PLANE::YZ) {
		STRAIGHT_FEED(lineno, p.x, P1.NURBS_X, P1.NURBS_Y, p.a,
			      p.b, p.c, p.u, p.v, p.w);
	}
	if (canon.activePlane == CANON_PLANE::XZ) {
		STRAIGHT_FEED(lineno, P1.NURBS_Y, p.y, P1.NURBS_X, p.a,
			      p.b, p.c, p.u, p.v, p.w);
	}

	double a = 0, du = 0;
	if (k >= 3) {
		for (double l_ = dl; l_ <= ltot - dl; l_ = l_ + dl) {
			u_l =
			    nurbs_uj_l(l_, span_knot_vector, lenght_vector,
				       nurbs_costant);
			du = abs(u_l - a);

			if (u_l >= a) {	// fa un controllo per rimediare a eventuali  errori groddolani di approssimazione
				P1x =
				    nurbs_G6_point_x(u_l, k,
						     nurbs_control_points,
						     knot_vector);
				if (canon.activePlane == CANON_PLANE::XY) {
					STRAIGHT_FEED(lineno, P1x.NURBS_X,
						      P1x.NURBS_Y, p.z,
						      p.a, p.b, p.c, p.u,
						      p.v, p.w);
				}
				if (canon.activePlane == CANON_PLANE::YZ) {
					STRAIGHT_FEED(lineno, p.x,
						      P1x.NURBS_X,
						      P1x.NURBS_Y, p.a,
						      p.b, p.c, p.u, p.v,
						      p.w);
				}
				if (canon.activePlane == CANON_PLANE::XZ) {
					STRAIGHT_FEED(lineno, P1x.NURBS_Y,
						      p.y, P1x.NURBS_X,
						      p.a, p.b, p.c, p.u,
						      p.v, p.w);
				}
				a = u_l;
			} else {
				u_l = a + du / 4;
				P1x =
				    nurbs_G6_point_x(u_l, k,
						     nurbs_control_points,
						     knot_vector);
				if (canon.activePlane == CANON_PLANE::XY) {
					STRAIGHT_FEED(lineno, P1x.NURBS_X,
						      P1x.NURBS_Y, p.z,
						      p.a, p.b, p.c, p.u,
						      p.v, p.w);
				}
				if (canon.activePlane == CANON_PLANE::YZ) {
					STRAIGHT_FEED(lineno, p.x,
						      P1x.NURBS_X,
						      P1x.NURBS_Y, p.a,
						      p.b, p.c, p.u, p.v,
						      p.w);
				}
				if (canon.activePlane == CANON_PLANE::XZ) {
					STRAIGHT_FEED(lineno, P1x.NURBS_Y,
						      p.y, P1x.NURBS_X,
						      p.a, p.b, p.c, p.u,
						      p.v, p.w);
				}
				a = u_l;
			}
		}
		A6 = nurbs_G6_Nmix_creator(knot_vector[n + k], k, n + 1,
					   knot_vector);
		P1 = nurbs_G6_pointx(knot_vector[n + k], k,
				     nurbs_control_points, knot_vector,
				     A6);
		if (canon.activePlane == CANON_PLANE::XY) {
			STRAIGHT_FEED(lineno, P1.NURBS_X, P1.NURBS_Y, p.z,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::YZ) {
			STRAIGHT_FEED(lineno, p.x, P1.NURBS_X, P1.NURBS_Y,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::XZ) {
			STRAIGHT_FEED(lineno, P1.NURBS_Y, p.y, P1.NURBS_X,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		span_knot_vector.clear();
		lenght_vector.clear();
		Du_span_knot_vector.clear();
		A6.clear();
	} else {
		for (double l_ = dl; l_ <= ltot - dl; l_ = l_ + dl) {
			u_l =
			    nurbs_uj_l(l_, span_knot_vector, lenght_vector,
				       nurbs_costant);
			du = abs(u_l - a);

			if (u_l >= a) {	// fa un controllo per rimediare a eventuali  errori grossolani di approssimazione
				A6 = nurbs_G6_Nmix_creator(u_l, k, n + 1,
							   knot_vector);
				P1 = nurbs_G6_pointx(u_l, k,
						     nurbs_control_points,
						     knot_vector, A6);
				if (canon.activePlane == CANON_PLANE::XY) {
					STRAIGHT_FEED(lineno, P1.NURBS_X,
						      P1.NURBS_Y, p.z, p.a,
						      p.b, p.c, p.u, p.v,
						      p.w);
				}
				if (canon.activePlane == CANON_PLANE::YZ) {
					STRAIGHT_FEED(lineno, p.x,
						      P1.NURBS_X,
						      P1.NURBS_Y, p.a, p.b,
						      p.c, p.u, p.v, p.w);
				}
				if (canon.activePlane == CANON_PLANE::XZ) {
					STRAIGHT_FEED(lineno, P1.NURBS_Y,
						      p.y, P1.NURBS_X, p.a,
						      p.b, p.c, p.u, p.v,
						      p.w);
				}
				a = u_l;
			} else {
				u_l = a + du / 4;	// il precedente valore di u è incrementato di 1/4;
				A6 = nurbs_G6_Nmix_creator(u_l, k, n + 1,
							   knot_vector);
				P1 = nurbs_G6_pointx(u_l, k,
						     nurbs_control_points,
						     knot_vector, A6);
				if (canon.activePlane == CANON_PLANE::XY) {
					STRAIGHT_FEED(lineno, P1.NURBS_X,
						      P1.NURBS_Y, p.z, p.a,
						      p.b, p.c, p.u, p.v,
						      p.w);
				}
				if (canon.activePlane == CANON_PLANE::YZ) {
					STRAIGHT_FEED(lineno, p.x,
						      P1.NURBS_X,
						      P1.NURBS_Y, p.a, p.b,
						      p.c, p.u, p.v, p.w);
				}
				if (canon.activePlane == CANON_PLANE::XZ) {
					STRAIGHT_FEED(lineno, P1.NURBS_Y,
						      p.y, P1.NURBS_X, p.a,
						      p.b, p.c, p.u, p.v,
						      p.w);
				}
			}
		}
		A6 = nurbs_G6_Nmix_creator(knot_vector[n + k], k, n + 1,
					   knot_vector);
		P1 = nurbs_G6_pointx(knot_vector[n + k], k,
				     nurbs_control_points, knot_vector,
				     A6);
		if (canon.activePlane == CANON_PLANE::XY) {
			STRAIGHT_FEED(lineno, P1.NURBS_X, P1.NURBS_Y, p.z,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::YZ) {
			STRAIGHT_FEED(lineno, p.x, P1.NURBS_X, P1.NURBS_Y,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::XZ) {
			STRAIGHT_FEED(lineno, P1.NURBS_Y, p.y, P1.NURBS_X,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		span_knot_vector.clear();
		lenght_vector.clear();
		Du_span_knot_vector.clear();
		A6.clear();
	}
}

// G6.2 Q_option=2=NICC Interpolazione NURBS con movimento circolare
// G6.2 Q_option=2=NICC NURBS interpolation with circular motion
//-----------------------------------------------------------------------------------------------------------------------------------------
void NURBS_FEED_G6_2_WITH_CIRCULAR_MOTION(int lineno,
					  const std::vector<NURBS_G6_CONTROL_POINT>& nurbs_control_points,
					  const std::vector<double>& knot_vector,
					  unsigned int k, double feedrate)
{
	flush_segments();
	unsigned int n = nurbs_control_points.size() - 1 - k;
	std::vector < double >span_knot_vector =
	    nurbs_interval_span_knot_vector_creator(n, k, knot_vector);
	std::vector<double> lenght_vector =
	    nurbs_lenght_vector_creator(k, nurbs_control_points,
					knot_vector, span_knot_vector);
	std::vector<double> Du_span_knot_vector =
	    nurbs_Du_span_knot_vector_creator(k, nurbs_control_points,
					      knot_vector,
					      span_knot_vector);
	std::vector<double> nurbs_costant =
	    nurbs_costant_crator(span_knot_vector, lenght_vector,
				 Du_span_knot_vector);
	NURBS_PLANE_POINT P0, P1, P0T, P1T;
	double dl, T, ltot, u_l, alf;
	int alf1;
	T = 0.1;		// Tempo T di campionamento (multiplo)
	alf = (0.1 * 60 / (T * feedrate));
	alf1 = (int) alf;
	if (alf1 == 0) {
		alf1 = 1;
	}
	if (feedrate >= 1500) {
		feedrate = feedrate / 10;
	}
	dl = alf1 * (feedrate * T / 60);
	ltot =
	    nurbs_lenght_tot((lenght_vector.size() - 1), span_knot_vector,
			     lenght_vector);
	CANON_POSITION p = unoffset_and_unrotate_pos(canon.endPoint);
	to_prog(p);
	std::vector < std::vector < double >>A6;	//A6 è la matrice dove sono memorizzati i valori Ni,p(u) per dato valore di u

	A6 = nurbs_G6_Nmix_creator(knot_vector[0], k, n + 1, knot_vector);
	P1 = nurbs_G6_pointx(knot_vector[0], k, nurbs_control_points,
			     knot_vector, A6);
	if (canon.activePlane == CANON_PLANE::XY) {
		STRAIGHT_FEED(lineno, P1.NURBS_X, P1.NURBS_Y, p.z, p.a,
			      p.b, p.c, p.u, p.v, p.w);
	}
	if (canon.activePlane == CANON_PLANE::YZ) {
		STRAIGHT_FEED(lineno, p.x, P1.NURBS_X, P1.NURBS_Y, p.a,
			      p.b, p.c, p.u, p.v, p.w);
	}
	if (canon.activePlane == CANON_PLANE::XZ) {
		STRAIGHT_FEED(lineno, P1.NURBS_Y, p.y, P1.NURBS_X, p.a,
			      p.b, p.c, p.u, p.v, p.w);
	}
	double a = 0, du = 0;
	if (k >= 3) {		//l'algoritmo di De Boor non funziona per ordine <3 quindi uso la formulazione ricorsiva, ossia A6
		P0 = nurbs_G6_point_x(knot_vector[0], k,
				      nurbs_control_points, knot_vector);
		P0T =
		    nurbs_G6_tangent_x(knot_vector[0], k,
				       nurbs_control_points, knot_vector);
		for (double l_ = dl; l_ <= ltot - dl; l_ = l_ + dl) {
			u_l =
			    nurbs_uj_l(l_, span_knot_vector, lenght_vector,
				       nurbs_costant);
			du = abs(u_l - a);

			if (u_l >= a) {	// fa un controllo per rimediare a eventuali  errori grossolani di approssimazione
				P1 = nurbs_G6_point_x(u_l, k,
						      nurbs_control_points,
						      knot_vector);
				P1T =
				    nurbs_G6_tangent_x(u_l, k,
						       nurbs_control_points,
						       knot_vector);
				biarc(lineno, P0.NURBS_X, P0.NURBS_Y,
				      P0T.NURBS_X, P0T.NURBS_Y, P1.NURBS_X,
				      P1.NURBS_Y, P1T.NURBS_X,
				      P1T.NURBS_Y);
				P0 = P1;
				P0T = P1T;
				a = u_l;
			} else {
				u_l = a + du / 4;	// il precedente valore di u è incrementato della metta del precedente du;

				P1 = nurbs_G6_point_x(u_l, k,
						      nurbs_control_points,
						      knot_vector);
				P1T =
				    nurbs_G6_tangent_x(u_l, k,
						       nurbs_control_points,
						       knot_vector);
				biarc(lineno, P0.NURBS_X, P0.NURBS_Y,
				      P0T.NURBS_X, P0T.NURBS_Y, P1.NURBS_X,
				      P1.NURBS_Y, P1T.NURBS_X,
				      P1T.NURBS_Y);
				P0 = P1;
				P0T = P1T;
				a = u_l;
			}
		}
		A6 = nurbs_G6_Nmix_creator(knot_vector[n + k], k, n + 1,
					   knot_vector);
		P1 = nurbs_G6_pointx(knot_vector[n + k], k,
				     nurbs_control_points, knot_vector,
				     A6);
		if (canon.activePlane == CANON_PLANE::XY) {
			STRAIGHT_FEED(lineno, P1.NURBS_X, P1.NURBS_Y, p.z,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::YZ) {
			STRAIGHT_FEED(lineno, p.x, P1.NURBS_X, P1.NURBS_Y,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::XZ) {
			STRAIGHT_FEED(lineno, P1.NURBS_Y, p.y, P1.NURBS_X,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		span_knot_vector.clear();
		lenght_vector.clear();
		Du_span_knot_vector.clear();
		A6.clear();
	} else {
		for (double l_ = dl; l_ <= ltot - dl; l_ = l_ + dl) {
			u_l =
			    nurbs_uj_l(l_, span_knot_vector, lenght_vector,
				       nurbs_costant);
			du = abs(u_l - a);
			if (u_l >= a) {
				A6 = nurbs_G6_Nmix_creator(u_l, k, n + 1,
							   knot_vector);
				P1 = nurbs_G6_pointx(u_l, k,
						     nurbs_control_points,
						     knot_vector, A6);
				if (canon.activePlane == CANON_PLANE::XY) {
					STRAIGHT_FEED(lineno, P1.NURBS_X,
						      P1.NURBS_Y, p.z, p.a,
						      p.b, p.c, p.u, p.v,
						      p.w);
				}
				if (canon.activePlane == CANON_PLANE::YZ) {
					STRAIGHT_FEED(lineno, p.x,
						      P1.NURBS_X,
						      P1.NURBS_Y, p.a, p.b,
						      p.c, p.u, p.v, p.w);
				}
				if (canon.activePlane == CANON_PLANE::XZ) {
					STRAIGHT_FEED(lineno, P1.NURBS_Y,
						      p.y, P1.NURBS_X, p.a,
						      p.b, p.c, p.u, p.v,
						      p.w);
				}
				a = u_l;
			} else {	// fa un controllo per rimediare a eventuali  errori grossolani di approssimazione
				u_l = a + du / 4;
				A6 = nurbs_G6_Nmix_creator(u_l, k, n + 1,
							   knot_vector);
				P1 = nurbs_G6_pointx(u_l, k,
						     nurbs_control_points,
						     knot_vector, A6);
				if (canon.activePlane == CANON_PLANE::XY) {
					STRAIGHT_FEED(lineno, P1.NURBS_X,
						      P1.NURBS_Y, p.z, p.a,
						      p.b, p.c, p.u, p.v,
						      p.w);
				}
				if (canon.activePlane == CANON_PLANE::YZ) {
					STRAIGHT_FEED(lineno, p.x,
						      P1.NURBS_X,
						      P1.NURBS_Y, p.a, p.b,
						      p.c, p.u, p.v, p.w);
				}
				if (canon.activePlane == CANON_PLANE::XZ) {
					STRAIGHT_FEED(lineno, P1.NURBS_Y,
						      p.y, P1.NURBS_X, p.a,
						      p.b, p.c, p.u, p.v,
						      p.w);
				}
				a = u_l;
			}
		}
		A6 = nurbs_G6_Nmix_creator(knot_vector[n + k], k, n + 1,
					   knot_vector);
		P1 = nurbs_G6_pointx(knot_vector[n + k], k,
				     nurbs_control_points, knot_vector,
				     A6);
		if (canon.activePlane == CANON_PLANE::XY) {
			STRAIGHT_FEED(lineno, P1.NURBS_X, P1.NURBS_Y, p.z,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::YZ) {
			STRAIGHT_FEED(lineno, p.x, P1.NURBS_X, P1.NURBS_Y,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::XZ) {
			STRAIGHT_FEED(lineno, P1.NURBS_Y, p.y, P1.NURBS_X,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		span_knot_vector.clear();
		lenght_vector.clear();
		Du_span_knot_vector.clear();
		A6.clear();
	}
}

// G6.2/G6.3 Q_option=1=NICU interpolazione NURBS con biarchi, du=cost
// G6.2/G6.3 Q_option=1=NICU NURBS interpolation with biarc, du=const
//-----------------------------------------------------------------------------------------------------------------------------------------
void NURBS_FEED_G6_2_WITH_BIARCH_DU_CONST(int lineno,
					  const std::vector<NURBS_G6_CONTROL_POINT>& nurbs_control_points,
					  const std::vector<double>& knot_vector,
					  unsigned int k, double /*feedrate*/)
{
	double u = knot_vector[0];
	int dim = nurbs_control_points.size();
	unsigned int n = dim - k - 1;
	double umax = knot_vector[knot_vector.size() - 1];
	unsigned int div = (dim - k) * 15;

	std::vector<std::vector<double>> A6;
	if (k >= 3) {
		NURBS_PLANE_POINT P1, P0, P0T, P1T;
		CANON_POSITION p =
		    unoffset_and_unrotate_pos(canon.endPoint);
		to_prog(p);

		A6 = nurbs_G6_Nmix_creator(knot_vector[0], k, n + 1,
					   knot_vector);
		P1 = nurbs_G6_pointx(knot_vector[0], k,
				     nurbs_control_points, knot_vector,
				     A6);
		if (canon.activePlane == CANON_PLANE::XY) {
			STRAIGHT_FEED(lineno, P1.NURBS_X, P1.NURBS_Y, p.z,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::YZ) {
			STRAIGHT_FEED(lineno, p.x, P1.NURBS_X, P1.NURBS_Y,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::XZ) {
			STRAIGHT_FEED(lineno, P1.NURBS_Y, p.y, P1.NURBS_X,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		P0 = nurbs_G6_point_x(knot_vector[0], k,
				      nurbs_control_points, knot_vector);
		P0T =
		    nurbs_G6_tangent_x(knot_vector[0], k,
				       nurbs_control_points, knot_vector);
		double du = umax / div;
		for (u = du; u <= (umax - du); u = u + du) {
			P1 = nurbs_G6_point_x(u, k, nurbs_control_points,
					      knot_vector);
			P1T =
			    nurbs_G6_tangent_x(u, k, nurbs_control_points,
					       knot_vector);
			biarc(lineno, P0.NURBS_X, P0.NURBS_Y, P0T.NURBS_X,
			      P0T.NURBS_Y, P1.NURBS_X, P1.NURBS_Y,
			      P1T.NURBS_X, P1T.NURBS_Y);
			P0 = P1;
			P0T = P1T;
		}

		A6 = nurbs_G6_Nmix_creator(umax, k, n + 1, knot_vector);
		P1 = nurbs_G6_pointx(umax, k, nurbs_control_points,
				     knot_vector, A6);
		if (canon.activePlane == CANON_PLANE::XY) {
			STRAIGHT_FEED(lineno, P1.NURBS_X, P1.NURBS_Y, p.z,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::YZ) {
			STRAIGHT_FEED(lineno, p.x, P1.NURBS_X, P1.NURBS_Y,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::XZ) {
			STRAIGHT_FEED(lineno, P1.NURBS_Y, p.y, P1.NURBS_X,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		A6.clear();
	} else {
		NURBS_PLANE_POINT P1;

		CANON_POSITION p =
		    unoffset_and_unrotate_pos(canon.endPoint);
		to_prog(p);
		A6 = nurbs_G6_Nmix_creator(knot_vector[0], k, n + 1,
					   knot_vector);
		P1 = nurbs_G6_pointx(knot_vector[0], k,
				     nurbs_control_points, knot_vector,
				     A6);
		if (canon.activePlane == CANON_PLANE::XY) {
			STRAIGHT_FEED(lineno, P1.NURBS_X, P1.NURBS_Y, p.z,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::YZ) {
			STRAIGHT_FEED(lineno, p.x, P1.NURBS_X, P1.NURBS_Y,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::XZ) {
			STRAIGHT_FEED(lineno, P1.NURBS_Y, p.y, P1.NURBS_X,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		double du = umax / div;
		for (u = du; u <= (umax - du); u = u + du) {
			P1 = nurbs_G6_point_x(u, k, nurbs_control_points,
					      knot_vector);
			if (canon.activePlane == CANON_PLANE::XY) {
				STRAIGHT_FEED(lineno, P1.NURBS_X,
					      P1.NURBS_Y, p.z, p.a, p.b,
					      p.c, p.u, p.v, p.w);
			}
			if (canon.activePlane == CANON_PLANE::YZ) {
				STRAIGHT_FEED(lineno, p.x, P1.NURBS_X,
					      P1.NURBS_Y, p.a, p.b, p.c,
					      p.u, p.v, p.w);
			}
			if (canon.activePlane == CANON_PLANE::XZ) {
				STRAIGHT_FEED(lineno, P1.NURBS_Y, p.y,
					      P1.NURBS_X, p.a, p.b, p.c,
					      p.u, p.v, p.w);
			}
		}
		A6 = nurbs_G6_Nmix_creator(knot_vector[n + k], k, n + 1,
					   knot_vector);
		P1 = nurbs_G6_pointx(knot_vector[n + k], k,
				     nurbs_control_points, knot_vector,
				     A6);
		if (canon.activePlane == CANON_PLANE::XY) {
			STRAIGHT_FEED(lineno, P1.NURBS_X, P1.NURBS_Y, p.z,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::YZ) {
			STRAIGHT_FEED(lineno, p.x, P1.NURBS_X, P1.NURBS_Y,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		if (canon.activePlane == CANON_PLANE::XZ) {
			STRAIGHT_FEED(lineno, P1.NURBS_Y, p.y, P1.NURBS_X,
				      p.a, p.b, p.c, p.u, p.v, p.w);
		}
		A6.clear();
	}
}

//-----------------------------------------------------------------------------------------------------------------------------------------
void NURBS_FEED_DIVIDE(int lineno,
		       std::vector<NURBS_G6_CONTROL_POINT>
		       nurbs_control_points,
		       std::vector<double> knot_vector,
		       unsigned int nurbs_order, double feedrate,
		       int Q_option)
{
	std::vector<double> knot_vector_new = knot_vector;
	int k1 = knot_vector.size() / 2 - 1;
	double ut;
	ut = (knot_vector[k1] + 1);
	//printf("ut: %f (F: %s L: %d)\n", ut, __FILE__, __LINE__);

	//SEGMENTO NURBS 1
	std::vector < NURBS_CONTROL_POINT > nurbs_control_points1;
	// si passa il valore u in corrispondenza del quale suddividere la curva
	// der u-Wert wird übergeben, bei dem die Kurve geteilt werden soll
	std::vector < double >control_point_nurbs1_new1 =
	    nurbs_G6_new_control_point_nurbs1(ut, nurbs_order,
					      nurbs_control_points,
					      knot_vector);

	NURBS_CONTROL_POINT C_P1;
	for (long unsigned int i = 0; i < control_point_nurbs1_new1.size();
	     i = i + 3) {
		C_P1.NURBS_X = control_point_nurbs1_new1[i + 0];
		C_P1.NURBS_Y = control_point_nurbs1_new1[i + 1];
		C_P1.NURBS_W = control_point_nurbs1_new1[i + 2];
		nurbs_control_points1.push_back(C_P1);	//1
	}

	//SEGMENTO NURBS 2
	//printf("*- SEGMENTO NURBS 2 ---------------------------------------- (%s %d)\n", __FILE__,__LINE__);
	//Secondo segmento NURBS
	// si passa il valore u in corrispondenza del quale suddividere la curva
	// der u-Wert wird übergeben, bei dem die Kurve geteilt werden soll
	std::vector<double> control_point_nurbs2_new2 =
	    nurbs_G6_new_control_point_nurbs2(ut, nurbs_order,
					      nurbs_control_points,
					      knot_vector);

	std::vector<NURBS_CONTROL_POINT> nurbs_control_points2;
	NURBS_CONTROL_POINT C_P2;
	for (long unsigned int i = 0; i < control_point_nurbs2_new2.size();
	     i = i + 3) {
		C_P2.NURBS_X = control_point_nurbs2_new2[i];
		C_P2.NURBS_Y = control_point_nurbs2_new2[i + 1];
		C_P2.NURBS_W = control_point_nurbs2_new2[i + 2];
		nurbs_control_points2.push_back(C_P2);	//1
	}

	for (int j_segment = 0; j_segment <= 1; ++j_segment) {
		// ridefinisco Control_point per il primo SGMENTO (1) NURBS
		// ich definiere Control_point für die ersten SGMENTO (1) NURBS neu
		nurbs_control_points.clear();
		NURBS_G6_CONTROL_POINT CPU = {};
		if (j_segment == 0) {
			for (unsigned j = 0;
			     j < nurbs_control_points1.size(); ++j) {
				CPU.NURBS_X =
				    nurbs_control_points1[j].NURBS_X;
				CPU.NURBS_Y =
				    nurbs_control_points1[j].NURBS_Y;
				CPU.NURBS_R = nurbs_control_points1[j].NURBS_W;	// peso del punto di controll // Kontrollpunktgewicht
				nurbs_control_points.push_back(CPU);
			}
			for (unsigned j = 0; j < nurbs_order; ++j) {
				nurbs_control_points.push_back(CPU);
			}
			knot_vector =
			    nurbs_G6_knot_vector_new_creator_sgment
			    (nurbs_order, nurbs_control_points);
		} else {
			for (unsigned j = 0;
			     j < nurbs_control_points2.size(); ++j) {
				CPU.NURBS_X =
				    nurbs_control_points2[j].NURBS_X;
				CPU.NURBS_Y =
				    nurbs_control_points2[j].NURBS_Y;
				CPU.NURBS_R = nurbs_control_points2[j].NURBS_W;	// peso del punto di controll
				nurbs_control_points.push_back(CPU);
			}

			// la porzione di codice aggiunge zeri, l'obiettivo è di far aumentare di k la dimenzione, questo in modo da farne coincidere le dimenzione rispetto a quando la suddivisione non avviene realizzata.
			// Der Teil des Codes fügt Nullen hinzu, das Ziel ist es, die Dimension um k zu erhöhen, um die Dimensionen in Bezug darauf zusammenfallen zu lassen, wenn die Unterteilung nicht stattfindet.
			for (unsigned j = 0; j < nurbs_order; ++j) {
				nurbs_control_points.push_back(CPU);
			}
			knot_vector =
			    nurbs_G6_knot_vector_new_creator_sgment
			    (nurbs_order, nurbs_control_points);
		}
		if ((nurbs_control_points.size() - nurbs_order) >
		    3 * nurbs_order) {
			NURBS_FEED_DIVIDE(lineno, nurbs_control_points, knot_vector, nurbs_order, feedrate, Q_option);	// recursiv
		} else {
			if (Q_option == 3) {
				NURBS_FEED_G6_2_WITH_LINEAR_MOTION(lineno,
								   nurbs_control_points,
								   knot_vector,
								   nurbs_order,
								   feedrate);
			} else {
				if (Q_option == 2) {
					NURBS_FEED_G6_2_WITH_CIRCULAR_MOTION
					    (lineno, nurbs_control_points,
					     knot_vector, nurbs_order,
					     feedrate);
				} else {
					if (Q_option == 1) {
						flush_segments();
						NURBS_FEED_G6_2_WITH_BIARCH_DU_CONST
						    (lineno,
						     nurbs_control_points,
						     knot_vector,
						     nurbs_order,
						     feedrate);
					} else {	//metodo misto, if there is a wrong code on #1 
						if (feedrate <= 300) {	//velocità di avanzamento 300mm/min //METODO MISTO
							//printf("G6.2_L_mist=interpolazione NURBS tramite movimento lineare (è il controllo a decidere di applicare tale metodo in funzione del valore ds)\n");
							//printf("G6.2_L_mist=NURBS interpolation using linear movement (it is the control that decides to apply this method according to the ds value)\n");
							NURBS_FEED_G6_2_WITH_LINEAR_MOTION
							    (lineno,
							     nurbs_control_points,
							     knot_vector,
							     nurbs_order,
							     feedrate);
						} else {	//SECONDA OPZIONE METODO MISTO
							//printf("G6.2_B_mist=interpolazione NURBS tramite movimento circolare (è il controllo a decidere di applicare tale metodo in funzione del valore ds)\n");
							NURBS_FEED_G6_2_WITH_CIRCULAR_MOTION
							    (lineno,
							     nurbs_control_points,
							     knot_vector,
							     nurbs_order,
							     feedrate);
						}
					}
				}
			}
		}
	}
}

//-----------------------------------------------------------------------------------------------------------------------------------------
//Non viene realizzata alcuna suddivisione in quanto il numero dei punti di controllo è <2*k =due volte l'ordine
//No subdivision is made as the number of control points is <3*k = twice the order
void NURBS_FEED_NO_SUBDIVISION(int lineno,
			       const std::vector<NURBS_G6_CONTROL_POINT>& nurbs_control_points,
			       const std::vector<double>& knot_vector,
			       unsigned int nurbs_order, double feedrate,
			       int Q_option)
{
	if (Q_option == 3) {
		NURBS_FEED_G6_2_WITH_LINEAR_MOTION(lineno,
						   nurbs_control_points,
						   knot_vector,
						   nurbs_order, feedrate);
	} else {
		if (Q_option == 2) {
			NURBS_FEED_G6_2_WITH_CIRCULAR_MOTION(lineno,
							     nurbs_control_points,
							     knot_vector,
							     nurbs_order,
							     feedrate);
		} else {
			if (Q_option == 1) {
				flush_segments();
				NURBS_FEED_G6_2_WITH_BIARCH_DU_CONST
				    (lineno, nurbs_control_points,
				     knot_vector, nurbs_order, feedrate);
			} else {	//metodo misto
				// this does not occur, because L is 1 or 2 or 3
				if (feedrate <= 300) {	//velocità di avanzamento 300mm/min
					//printf("G6.2_L_mist=interpolazione NURBS tramite movimento lineare (è il controllo a decidere di applicare tale metodo in funzione del valore ds)\n");
					//printf("G6.2_L_mist=NURBS interpolation using linear movement (it is the control that decides to apply this method according to the ds value)\n");
					NURBS_FEED_G6_2_WITH_LINEAR_MOTION
					    (lineno, nurbs_control_points,
					     knot_vector, nurbs_order,
					     feedrate);
				} else {	//SECONDA OPZIONE METODO MISTO
					//printf("G6.2_B_mist=interpolazione NURBS tramite movimento circolare (è il controllo a decidere di applicare tale metodo in funzione del valore ds)\n");
					//printf("G6.2_B_mist=NURBS interpolation via circular movement (it is the control that decides to apply this method according to the ds value)\n");
					NURBS_FEED_G6_2_WITH_CIRCULAR_MOTION
					    (lineno, nurbs_control_points,
					     knot_vector, nurbs_order,
					     feedrate);
				}
			}
		}
	}
}

/* Canon calls G_6_2 */
//-----------------------------------------------------------------------------------------------------------------------------------------
void NURBS_G6_FEED(int lineno,
		   const std::vector<NURBS_G6_CONTROL_POINT>& nurbs_control_points,
		   unsigned int nurbs_order,
		   double feedrate, int Q_option, CANON_PLANE /*plane*/)
{				// (L_option: NICU, NICL, NICC see publication from Lo Valvo and Drago) 
	int n = nurbs_control_points.size() - 1 - nurbs_order;
	std::vector<double> knot_vector =
	    nurbs_g6_knot_vector_creator(n, nurbs_order,
					 nurbs_control_points);

	if (n > (int) (3 * nurbs_order)) {
		//Operazione di verifica che eventualmente attiva la suddivisione della NURBS in segmenti
		//Verification operation which eventually activates the subdivision of the NURBS into segments

		//printf("n>3*k, è operata una suddivisione della curva NURBS;  n=%d\n",nurbs_control_points.size() - 1-k);
		//printf("n>3*k, a subdivision of the NURBS curve is made;  n=%ld (F: %s L: %d)\n",nurbs_control_points.size() - 1 - k, __FILE__, __LINE__);
		NURBS_FEED_DIVIDE(lineno, nurbs_control_points,
				  knot_vector, nurbs_order, feedrate,
				  Q_option);
	} else {
		// printf("n<3*k, Non è operata nessuna suddivisione della curva NURBS,  n=%d\n",n);
		//printf("n<3*k, No subdivision of the NURBS curve is made,  n=%d (F: %s L: %d)\n",n, __FILE__, __LINE__);
		NURBS_FEED_NO_SUBDIVISION(lineno, nurbs_control_points,
					  knot_vector, nurbs_order,
					  feedrate, Q_option);
	}
}
/**
 * Simple circular shift function for PM_CARTESIAN type.
 * Cycle around axes without changing the individual values. A circshift of -1
 * makes the X value become the new Y, Y become the Z, and Z become the new X.
 */
static PM_CARTESIAN circshift(PM_CARTESIAN & vec, int steps)
{
    int X=0,Y=1,Z=2;

    int s = 3;
    // Use mod to cycle indices around by steps
    X = (X + steps + s) % s;
    Y = (Y + steps + s) % s;
    Z = (Z + steps + s) % s;
    return PM_CARTESIAN(vec[X],vec[Y],vec[Z]);
}

#if 0
static CANON_POSITION get_axis_max_velocity()
{
    CANON_POSITION maxvel;
    maxvel.x = axis_valid(0) ? FROM_EXT_LEN(emcAxisGetMaxVelocity(0)) : 0.0;
    maxvel.y = axis_valid(1) ? FROM_EXT_LEN(emcAxisGetMaxVelocity(1)) : 0.0;
    maxvel.z = axis_valid(2) ? FROM_EXT_LEN(emcAxisGetMaxVelocity(2)) : 0.0;

    maxvel.a = axis_valid(3) ? FROM_EXT_ANG(emcAxisGetMaxVelocity(3)) : 0.0;
    maxvel.b = axis_valid(4) ? FROM_EXT_ANG(emcAxisGetMaxVelocity(4)) : 0.0;
    maxvel.c = axis_valid(5) ? FROM_EXT_ANG(emcAxisGetMaxVelocity(5)) : 0.0;

    maxvel.u = axis_valid(6) ? FROM_EXT_LEN(emcAxisGetMaxVelocity(6)) : 0.0;
    maxvel.v = axis_valid(7) ? FROM_EXT_LEN(emcAxisGetMaxVelocity(7)) : 0.0;
    maxvel.w = axis_valid(8) ? FROM_EXT_LEN(emcAxisGetMaxVelocity(8)) : 0.0;
    return maxvel;
}

static CANON_POSITION get_axis_max_acceleration()
{
    CANON_POSITION maxacc;
    maxacc.x = axis_valid(0) ? FROM_EXT_LEN(emcAxisGetMaxAcceleration(0)) : 0.0;
    maxacc.y = axis_valid(1) ? FROM_EXT_LEN(emcAxisGetMaxAcceleration(1)) : 0.0;
    maxacc.z = axis_valid(2) ? FROM_EXT_LEN(emcAxisGetMaxAcceleration(2)) : 0.0;

    maxacc.a = axis_valid(3) ? FROM_EXT_ANG(emcAxisGetMaxAcceleration(3)) : 0.0;
    maxacc.b = axis_valid(4) ? FROM_EXT_ANG(emcAxisGetMaxAcceleration(4)) : 0.0;
    maxacc.c = axis_valid(5) ? FROM_EXT_ANG(emcAxisGetMaxAcceleration(5)) : 0.0;

    maxacc.u = axis_valid(6) ? FROM_EXT_LEN(emcAxisGetMaxAcceleration(6)) : 0.0;
    maxacc.v = axis_valid(7) ? FROM_EXT_LEN(emcAxisGetMaxAcceleration(7)) : 0.0;
    maxacc.w = axis_valid(8) ? FROM_EXT_LEN(emcAxisGetMaxAcceleration(8)) : 0.0;
    return maxacc;
}

static double axis_motion_time(const CANON_POSITION & start, const CANON_POSITION & end)
{

    CANON_POSITION disp = end - start;
    CANON_POSITION times; 
    CANON_POSITION maxvel = get_axis_max_velocity();

    canon_debug(" in axis_motion_time\n");
    // For active axes, find the time required to reach the displacement in each axis
    int ind = 0;
    for (ind = 0; ind < 9; ++ind) {
        double v = maxvel[ind];
        if (v > 0.0) {
            times[ind] = fabs(disp[ind]) / v;
        } else {
            times[ind]=0;
        }
        canon_debug("  ind = %d, maxvel = %f, disp = %f, time = %f\n", ind, v, disp[ind], times[ind]);
    }

    return times.max();
}

// NOTE: not exactly times, comment TODO
static double axis_acc_time(const CANON_POSITION & start, const CANON_POSITION & end)
{

    CANON_POSITION disp = end - start;
    CANON_POSITION times; 
    CANON_POSITION maxacc = get_axis_max_acceleration();

    for (int i = 0; i < 9; ++i) {
        double a = maxacc[i];
        if (a > 0.0) {
            times[i] = fabs(disp[i]) / a;
        } else {
            times[i]=0;
        }
    }

    return times.max();
}
#endif

static void arc_send(int line_number, const PM_CARTESIAN &center_cart, const PM_CARTESIAN &normal_cart,
                     const PM_CARTESIAN &plane_x, const PM_CARTESIAN &plane_y, int shift_ind,
                     const PM_CARTESIAN &end_cart, const CANON_POSITION &endpt, int rotation);

// An arc through the kinematics is cut the way a straight move is: where
// its cap changes along it, and where motion would not land on the joints
// a piece ends on.  Where it passes a pole, the stretch about the pole
// goes as a chord, for the straight moves' pieces to take through the
// pole, the chord no further from the arc than G64 Q, or a millionth of
// a millimetre.  Pieces of one turn or less only.
struct KinsArcWhole {
    PmCircle circle;            // in canon's units
    CANON_POSITION from, to;
    PM_CARTESIAN center, normal, plane_x, plane_y;
    int shift_ind, rotation;
};

static int kins_arc_pieces_left;

static CANON_POSITION kins_arc_at(const KinsArcWhole &w, double f)
{
    PmCartesian p;
    CANON_POSITION at = kins_between(w.from, w.to, f);

    if (f >= 1.0) { return w.to; }
    pmCirclePoint(&w.circle, f * w.circle.angle, &p);
    at.x = p.x;
    at.y = p.y;
    at.z = p.z;
    return at;
}

// the arc from canon.endPoint to f, with its centre in the plane of its
// end, the way ARC_FEED puts the centre of the whole arc
static bool kins_arc_piece_at(const KinsArcWhole &w, double f, motion_planning::SegmentArc *arc, PM_CARTESIAN *center)
{
    const CANON_POSITION to = kins_arc_at(w, f);
    const PM_CARTESIAN end(to.x, to.y, to.z);
    PmCartesian s = { canon.endPoint.x, canon.endPoint.y, canon.endPoint.z };
    PmCartesian e = { to.x, to.y, to.z };
    PmCartesian c, n = { w.normal.x, w.normal.y, w.normal.z };

    *center = w.center + w.normal * dot(end - w.center, w.normal);
    c = (PmCartesian){ center->x, center->y, center->z };
    arc->ends.start = to_ext_pose(canon.endPoint);
    arc->ends.end = to_ext_pose(to);
    arc->scale = TO_EXT_LEN(1.0);
    arc->line = false;
    return pmCircleInit(&arc->circle, &s, &e, &c, &n, w.rotation > 0 ? 0 : -1) == 0;
}

// the cap of the piece from canon.endPoint to f, read and not said; the
// joints canon holds are left at the start, and the ones the piece ends
// on are handed out
static bool kins_arc_plan(const KinsArcWhole &w, double f, motion_planning::SegmentArc *arc,
                          motion_planning::SegmentCap *cap, double *ends)
{
    KinematicsUserContext *ctx = kins_here();
    PM_CARTESIAN center;
    KinsTravel travel;
    double held[EMCMOT_MAX_JOINTS], vel, acc, length, helix;

    if (!ctx || !kins_arc_piece_at(w, f, arc, &center)) { return false; }
    pmCartMag(&arc->circle.rHelix, &helix);
    length = TO_EXT_LEN(hypot(arc->circle.angle * arc->circle.radius, helix));
    if (!(length > 0.0)) { return false; }
    for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) { held[j] = kins.joints[j]; }
    kins.cutting = true;
    kins_cap(ctx, &arc->ends.start, &arc->ends.end, length,
             kins_samples(&arc->ends.start, &arc->ends.end, fabs(arc->circle.angle) * 180.0 / M_PI),
             motion_planning::segmentArcPose, arc, &vel, &acc, &travel, cap);
    kins.cutting = false;
    for (int j = 0; j < EMCMOT_MAX_JOINTS; j++) {
        ends[j] = kins.joints[j];
        kins.joints[j] = held[j];
    }
    return true;
}

static void kins_arc_send(int line_number, const KinsArcWhole &w, double f)
{
    const CANON_POSITION to = kins_arc_at(w, f);
    const PM_CARTESIAN end(to.x, to.y, to.z);
    const PM_CARTESIAN center = w.center + w.normal * dot(end - w.center, w.normal);

    arc_send(line_number, center, w.normal, w.plane_x, w.plane_y, w.shift_ind, end, to,
             w.rotation > 0 ? 1 : -1);
}

// a piece from f0 to f, cut again in two while motion would not find the
// joints it ends on
static void kins_arc_piece(int line_number, const KinsArcWhole &w, double f0, double f, int depth = 0)
{
    motion_planning::SegmentCap cap;
    motion_planning::SegmentArc arc;
    double ends[EMCMOT_MAX_JOINTS];

    if (depth < 3 && kins_arc_plan(w, f, &arc, &cap, ends) && !cap.jump && !cap.unanswered
        && !kins_lands(kins_arc_at(w, f), ends)) {
        kins_arc_piece(line_number, w, f0, 0.5 * (f0 + f), depth + 1);
        kins_arc_piece(line_number, w, 0.5 * (f0 + f), f, depth + 1);
        return;
    }
    kins_arc_send(line_number, w, f);
}

// how far either side of a point of the arc, as a share of it, a chord
// keeps within the tolerance of it
static double kins_arc_chord(const KinsArcWhole &w)
{
    double tol = canon.motionMode == CANON_CONTINUOUS ? canon.naivecamTolerance : 0.0;
    const double r = w.circle.radius + fabs(w.circle.spiral);

    tol = fmax(tol, 1e-6);
    if (!(fabs(w.circle.angle) > 0.0)) { return 1.0; }
    return (tol >= r ? M_PI : acos(1.0 - tol / r)) / fabs(w.circle.angle);
}

static void kins_arc_cut(int line_number, const KinsArcWhole &w, double f0, double f1, int depth)
{
    motion_planning::SegmentCap cap;
    motion_planning::SegmentArc arc;
    double ends[EMCMOT_MAX_JOINTS], at = -1.0;
    const double hair = 1e-6;

    if (depth >= KINS_PIECE_DEPTH || kins_arc_pieces_left <= 0 || refusal.pending
        || !kins_arc_plan(w, f1, &arc, &cap, ends)) {
        kins_arc_send(line_number, w, f1);
        return;
    }
    kins_arc_pieces_left--;
    // where along the piece the tool passes a pole, if it does
    if (cap.jump) {
        at = cap.jump_at;
    } else if (cap.warp) {
        at = cap.warp_at;
    } else {
        double near_at, near_by;
        if (kins_pole_near_path(arc.ends.start, arc.ends.end, motion_planning::segmentArcPose, &arc,
                                fmax(KINS_NEAR_POLE, khal.pole_limit), &near_at, &near_by)
            && (near_by < KINS_NEAR_POLE || near_by <= khal.pole_limit)) {
            at = near_at;
        }
    }
    if (at >= 0.0) {
        const double fp = f0 + at * (f1 - f0), h = kins_arc_chord(w);
        const double a = fmax(f0, fp - h), b = fmin(f1, fp + h);
        if (a > f0 + hair) { kins_arc_cut(line_number, w, f0, a, depth + 1); }
        kins_straight_pieces(feed_piece, true, line_number, _tag, kins_arc_at(w, b < f1 - hair ? b : f1), 0);
        if (b < f1 - hair) { kins_arc_cut(line_number, w, b, f1, depth + 1); }
        return;
    }
    if (cap.cuts) {
        double from = f0;
        for (int i = 0; i < cap.cuts; i++) {
            const double f = f0 + cap.cut_at[i] * (f1 - f0);
            kins_arc_piece(line_number, w, from, f);
            from = f;
        }
        kins_arc_piece(line_number, w, from, f1);
        return;
    }
    kins_arc_piece(line_number, w, f0, f1);
}

static void kins_arc_pieces(int line_number, const PM_CARTESIAN &center, const PM_CARTESIAN &normal,
                            const PM_CARTESIAN &plane_x, const PM_CARTESIAN &plane_y, int shift_ind,
                            const PM_CARTESIAN &end, const CANON_POSITION &endpt, int rotation)
{
    KinsArcWhole w;
    PmCartesian s = { canon.endPoint.x, canon.endPoint.y, canon.endPoint.z };
    PmCartesian e = { end.x, end.y, end.z }, c = { center.x, center.y, center.z };
    PmCartesian n = { normal.x, normal.y, normal.z };

    if (abs(rotation) != 1 || canon.feed_mode || canon.spindle[canon.spindle_num].synched
        || !kins_here() || pmCircleInit(&w.circle, &s, &e, &c, &n, rotation > 0 ? 0 : -1) != 0) {
        arc_send(line_number, center, normal, plane_x, plane_y, shift_ind, end, endpt, rotation);
        return;
    }
    w.from = canon.endPoint;
    w.to = endpt;
    w.center = center;
    w.normal = normal;
    w.plane_x = plane_x;
    w.plane_y = plane_y;
    w.shift_ind = shift_ind;
    w.rotation = rotation;
    kins_arc_pieces_left = KINS_PIECES;
    kins_arc_cut(line_number, w, 0.0, 1.0, 0);
}

void ARC_FEED(int line_number, 
				double first_end, double second_end,
				double first_axis, double second_axis, int rotation,
				double axis_end_point, 
				double a, double b, double c,
				double u, double v, double w)
{


	canon_debug("line = %d\n", line_number);
	canon_debug("first_end = %f, second_end = %f\n", first_end,second_end);

    // the naive cam detector works on the world XY projection of the arc,
    // which a tilted work plane takes out of the XY plane
    if( canon.activePlane == CANON_PLANE::XY && canon.motionMode == CANON_CONTINUOUS && !canon.g68Active && !g5x_tilted()) {
		double mx, my;
		double lx, ly, lz;
		double unused = 0;

		get_last_pos(lx, ly, lz);

        double fe=FROM_PROG_LEN(first_end), se=FROM_PROG_LEN(second_end), ae=FROM_PROG_LEN(axis_end_point);
		double fa=FROM_PROG_LEN(first_axis), sa=FROM_PROG_LEN(second_axis);
		rotate_and_offset_pos(fe, se, ae, unused, unused, unused, unused, unused, unused);
		rotate_and_offset_pos(fa, sa, unused, unused, unused, unused, unused, unused, unused);
        if (chord_deviation(lx, ly, fe, se, fa, sa, rotation, mx, my) < canon.naivecamTolerance) {
			a = FROM_PROG_AX(AXIS_A, a);
			b = FROM_PROG_AX(AXIS_B, b);
			c = FROM_PROG_AX(AXIS_C, c);
			u = FROM_PROG_AX(AXIS_U, u);
			v = FROM_PROG_AX(AXIS_V, v);
			w = FROM_PROG_AX(AXIS_W, w);

			rotate_and_offset_pos(unused, unused, unused, a, b, c, u, v, w);
			see_segment(line_number, _tag, mx, my,
									(lz + ae)/2, 
									(canon.endPoint.a + a)/2, 
									(canon.endPoint.b + b)/2, 
									(canon.endPoint.c + c)/2, 
									(canon.endPoint.u + u)/2, 
									(canon.endPoint.v + v)/2, 
									(canon.endPoint.w + w)/2);
			see_segment(line_number, _tag, fe, se, ae, a, b, c, u, v, w);
			return;
			}
		}

    flush_segments();

    // Start by defining 3D points for the motion end and center.
    PM_CARTESIAN end_cart(first_end, second_end, axis_end_point);
    PM_CARTESIAN center_cart(first_axis, second_axis, axis_end_point);
    PM_CARTESIAN normal_cart(0.0,0.0,1.0);
    PM_CARTESIAN plane_x(1.0,0.0,0.0);
    PM_CARTESIAN plane_y(0.0,1.0,0.0);


    canon_debug("start = %f %f %f\n",
            canon.endPoint.x,
            canon.endPoint.y,
            canon.endPoint.z);
    canon_debug("end = %f %f %f\n",
            end_cart.x,
            end_cart.y,
            end_cart.z);
    canon_debug("center = %f %f %f\n",
            center_cart.x,
            center_cart.y,
            center_cart.z);

    // Rearrange the X Y Z coordinates in the correct order based on the active plane (XY, YZ, or XZ)
    // KLUDGE CANON_PLANE is 1-indexed, hence the subtraction here to make a 0-index value
    int shift_ind = 0;
    switch(canon.activePlane) {
        case CANON_PLANE::XY:
            shift_ind = 0;
            break;
        case CANON_PLANE::XZ:
            shift_ind = -2;
            break;
        case CANON_PLANE::YZ:
            shift_ind = -1;
            break;
        case CANON_PLANE::UV:
        case CANON_PLANE::VW:
        case CANON_PLANE::UW:
            CANON_ERROR("Can't set plane in UVW axes, assuming XY");
            break;
    }

    canon_debug("active plane is %d, shift_ind is %d\n",canon.activePlane,shift_ind);
    end_cart = circshift(end_cart, shift_ind);
    center_cart = circshift(center_cart, shift_ind);
    normal_cart = circshift(normal_cart, shift_ind);
    plane_x = circshift(plane_x, shift_ind);
    plane_y = circshift(plane_y, shift_ind);

    canon_debug("normal = %f %f %f\n",
            normal_cart.x,
            normal_cart.y,
            normal_cart.z);

    canon_debug("plane_x = %f %f %f\n",
            plane_x.x,
            plane_x.y,
            plane_x.z);

    canon_debug("plane_y = %f %f %f\n",
            plane_y.x,
            plane_y.y,
            plane_y.z);
    // Define end point in PROGRAM units and convert to CANON
    CANON_POSITION endpt(0,0,0,a,b,c,u,v,w);
    from_prog(endpt);

    // Store permuted XYZ end position
    from_prog_len(end_cart);
    endpt.set_xyz(end_cart);

    // Convert to CANON units
    from_prog_len(center_cart);

    // Rotate and offset the new end point to be in the same coordinate system as the current end point
    rotate_and_offset(endpt);
    rotate_and_offset_xyz(center_cart);
    rotate_and_offset_xyz(end_cart);
    // Also rotate the basis vectors
    to_rotated(plane_x);
    to_rotated(plane_y);
    to_rotated(normal_cart);

    canon_debug("end = %f %f %f\n",
            end_cart.x,
            end_cart.y,
            end_cart.z);

    canon_debug("endpt = %f %f %f\n",
            endpt.x,
            endpt.y,
            endpt.z);
    canon_debug("center = %f %f %f\n",
            center_cart.x,
            center_cart.y,
            center_cart.z);

    canon_debug("normal = %f %f %f\n",
            normal_cart.x,
            normal_cart.y,
            normal_cart.z);
    kins_arc_pieces(line_number, center_cart, normal_cart, plane_x, plane_y, shift_ind,
                    end_cart, endpt, rotation);
}

// one arc, or a piece of one, from canon.endPoint to endpt: its rates, the
// kinematics' cap on them, and the move to motion
static void arc_send(int line_number, const PM_CARTESIAN &center_cart, const PM_CARTESIAN &normal_cart,
                     const PM_CARTESIAN &plane_x, const PM_CARTESIAN &plane_y, int shift_ind,
                     const PM_CARTESIAN &end_cart, const CANON_POSITION &endpt, int rotation)
{
    auto circularMoveMsg = std::make_unique<EMC_TRAJ_CIRCULAR_MOVE>();
    auto linearMoveMsg = std::make_unique<EMC_TRAJ_LINEAR_MOVE>();

    linearMoveMsg->feed_mode = canon.feed_mode;
    circularMoveMsg->feed_mode = canon.feed_mode;

    // Define displacement vectors from center to end and center to start (3D)
    PM_CARTESIAN end_rel = end_cart - center_cart;
    PM_CARTESIAN start_rel = canon.endPoint.xyz() - center_cart;

    // Project each displacement onto the active plane
    double p_end_1 = dot(end_rel,plane_x);
    double p_end_2 = dot(end_rel,plane_y);
    double p_start_1 = dot(start_rel,plane_x);
    double p_start_2 = dot(start_rel,plane_y);

    canon_debug("planar end = %f %f\n", p_end_1, p_end_2);
    canon_debug("planar start = %f %f\n", p_start_1, p_start_2);

    canon_debug("rotation = %d\n",rotation);

    // Use the "X" (1) and Y" (2) components of the planar projections to get
    // the starting and ending angle. Note that atan2 arguments are atan2(Y,X).
    double theta_start = atan2(p_start_2, p_start_1);
    double theta_end= atan2(p_end_2,p_end_1);
    double start_radius = hypot(p_start_1, p_start_2);
    double end_radius = hypot(p_end_1, p_end_2);
    canon_debug("radius = %f\n",start_radius);
    canon_debug("raw values: theta_end = %.17e, theta_start = %.17e\n", theta_end, theta_start);

    // Correct for angle wrap so that theta_end - theta_start > 0
    int is_clockwise = rotation < 0;

    // FIXME should be a constant in canon.hh or elsewhere
    const double min_arc_angle = 1e-12;

    if (is_clockwise) {
        if((theta_end + min_arc_angle) >= theta_start) theta_end -= M_PI * 2.0;
    } else {
        if((theta_end - min_arc_angle) <= theta_start) theta_end += M_PI * 2.0;
    }

    canon_debug("theta_end = %f, theta_start = %f\n", theta_end, theta_start);

    /*
       mapping of rotation to full turns:

       rotation full COUNTERCLOCKWISE turns (- implies clockwise)
       -------- -----
              0 none (linear move)
              1 0
              2 1
             -1 0
             -2 -1 
    */

    // Compute the number of FULL turns in addition to the principal angle
    int full_turns = 0;
    if (rotation > 1) {
        full_turns = rotation - 1;
    }
    if (rotation < -1) {
        full_turns = rotation + 1;
    }

    double angle = theta_end - theta_start;
    double full_angle = angle + 2.0 * M_PI * (double)full_turns;
    canon_debug("angle = %f\n", angle);
    canon_debug("full turns = %d\n", full_turns);

		canon_debug("full_angle = %.17e\n", full_angle);

    //Use total angle to get spiral properties
    double spiral = end_radius - start_radius;
    double dr = spiral / fabs(full_angle);
    double min_radius = fmin(start_radius, end_radius);
    double effective_radius = sqrt(dr*dr + min_radius*min_radius);

    // KLUDGE: assumes 0,1,2 for X Y Z
    // Find normal axis
    int norm_axis_ind = (2 - shift_ind) % 3;
    // Find maximum velocities and accelerations for planar axes
    int axis1 = (norm_axis_ind + 1) % 3;
    int axis2 = (norm_axis_ind + 2) % 3;

    canon_debug("axis1 = %d, axis2 = %d\n",axis1, axis2);

    // Get planar velocity bounds
    double v1 = FROM_EXT_LEN(emcAxisGetMaxVelocity(axis1));
    double v2 = FROM_EXT_LEN(emcAxisGetMaxVelocity(axis2));
    double v_max_axes = std::min(v1, v2);

    // Get planar acceleration bounds
    double a1 = FROM_EXT_LEN(emcAxisGetMaxAcceleration(axis1));
    double a2 = FROM_EXT_LEN(emcAxisGetMaxAcceleration(axis2));
    double a_max_axes = std::min(a1, a2);

    double j1 = FROM_EXT_LEN(emcAxisGetMaxJerk(axis1));
    double j2 = FROM_EXT_LEN(emcAxisGetMaxJerk(axis2));
    double j_min = MIN(j1, j2);

    if((canon.xy_rotation && canon.activePlane != CANON_PLANE::XY) || canon.g68Active || g5x_tilted()) {
        // also consider the third plane's constraint, which may get
        // involved since we're rotated.

        int axis3 = (norm_axis_ind + 3) % 3;
        if (axis_valid(axis3)) {
            double v3 = FROM_EXT_LEN(emcAxisGetMaxVelocity(axis3));
            double a3 = FROM_EXT_LEN(emcAxisGetMaxAcceleration(axis3));
            double j3 = FROM_EXT_LEN(emcAxisGetMaxJerk(axis3));
            v_max_axes = std::min(v3, v_max_axes);
            a_max_axes = std::min(a3, a_max_axes);
            j_min = MIN(j3, j_min);
        }
    }

    //FIXME allow tangential acceleration like in TP
    double a_max_normal = a_max_axes * sqrt(3.0)/2.0;
    canon_debug("a_max_axes = %f\n", a_max_axes);

    // Compute the centripetal acceleration
    double v_max_radial = sqrt(a_max_normal * effective_radius);
    canon_debug("v_max_radial = %f\n", v_max_radial);

    // Restrict our maximum velocity in-plane if need be
    double v_max_planar = std::min(v_max_radial, v_max_axes);
    canon_debug("v_max_planar = %f\n", v_max_planar);

    // Find the equivalent maximum velocity for a linear displacement
    // This accounts for speed restrictions due to helical and other axes
    kins.in_arc = true;
    VelData veldata = getStraightVelocity(endpt);

    // Compute spiral length, first by the minimum circular arc length
    double circular_length = min_radius * fabs(full_angle);
    // Then by linear approximation of the spiral arc length function of angle
    // TODO use quadratic approximation
    double spiral_length = hypot(circular_length, spiral);

    // Compute length along normal axis and total XYZ arc length
    double axis_len = dot(end_cart - canon.endPoint.xyz(), normal_cart);
    double total_xyz_length = hypot(spiral_length, axis_len);

    // Next, compute the minimum time that we must take to complete the segment. 
    // The motion computation gives us min time needed for the helical and auxiliary axes
    double t_max_motion = veldata.tmax;
    // Assumes worst case that velocity can be in any direction in the plane, so
    // we assume tangential velocity is always less than the planar velocity limit.
    // The spiral time is the min time needed to stay under the planar velocity limit.
    double t_max_spiral = spiral_length / v_max_planar;

    // Now, compute actual XYZ max velocity from this min time and the total arc length
    double t_max = fmax(t_max_motion, t_max_spiral);

    double v_max = total_xyz_length / t_max;
    canon_debug("v_max = %f\n", v_max);


//COMPUTE ACCEL
    
    // Use "straight" acceleration measure to compute acceleration bounds due
    // to non-circular components (helical axis, other axes)
    AccelData accdata = getStraightAcceleration(endpt);
    kins.in_arc = false;

    double tt_max_motion = accdata.tmax;
    double tt_max_spiral = spiral_length / a_max_axes;
    double tt_max = fmax(tt_max_motion, tt_max_spiral);

    // a_max could be higher than a_max_axes, but the projection onto the
    // circle plane and helical axis will still be within limits
    double a_max = total_xyz_length / tt_max;

    // and what the joints allow along the arc, through the kinematics
    {
        double kvel, kacc;
        if (kins_arc_cap(center_cart, normal_cart, end_cart, endpt, rotation,
                         total_xyz_length, full_angle, &kvel, &kacc)) {
            v_max = std::min(v_max, FROM_EXT_LEN(kvel));
            a_max = std::min(a_max, FROM_EXT_LEN(kacc));
        }
    }
    if (kins_dropped(line_number)) { return; }

    // Limit velocity by maximum
    double vel = std::min(canon.linearFeedRate, v_max);
    canon_debug("current F = %f\n",canon.linearFeedRate);
    canon_debug("vel = %f\n",vel);

    canon_debug("v_max = %f\n",v_max);
    canon_debug("a_max = %f\n",a_max);

    canon.cartesian_move = 1;

    if (rotation == 0) {
        // linear move
        // FIXME (Rob) Am I missing something? the P word should never be zero,
        // or we wouldn't be calling ARC_FEED
        linearMoveMsg->end = to_ext_pose(endpt);
        linearMoveMsg->type = EMC_MOTION_TYPE_ARC;
        linearMoveMsg->vel = toExtVel(vel);
        linearMoveMsg->ini_maxvel = toExtVel(v_max);
        linearMoveMsg->ini_maxjerk = toExtVel(j_min);
        linearMoveMsg->acc = toExtAcc(a_max);
        linearMoveMsg->indexer_jnum = -1;
        if(vel && a_max){
            interp_list.set_line_number(line_number);
            tag_and_send(std::move(linearMoveMsg), _tag);
        }
    } else {
        circularMoveMsg->end = to_ext_pose(endpt);

        // Convert internal center and normal to external units
        circularMoveMsg->center = to_ext_len(center_cart);
        circularMoveMsg->normal = to_ext_len(normal_cart);

        if (rotation > 0)
            circularMoveMsg->turn = rotation - 1;
        else
            // reverse turn
            circularMoveMsg->turn = rotation;

        circularMoveMsg->type = EMC_MOTION_TYPE_ARC;

        circularMoveMsg->vel = toExtVel(vel);
        circularMoveMsg->ini_maxvel = toExtVel(v_max);
        circularMoveMsg->ini_maxjerk = toExtVel(j_min);
        circularMoveMsg->acc = toExtAcc(a_max);

        //FIXME what happens if accel or vel is zero?
        // The end point is still updated, but nothing is added to the interp list
        // seems to be a crude way to indicate a zero length segment?
        if(vel && a_max) {
            interp_list.set_line_number(line_number);
            tag_and_send(std::move(circularMoveMsg), _tag);
        }
    }
    // update the end point
    canonUpdateEndPoint(endpt);
}


void DWELL(double seconds)
{
    auto delayMsg = std::make_unique<EMC_TRAJ_DELAY>();

    flush_segments();

    delayMsg->delay = seconds;

    interp_list.append(std::move(delayMsg));
}

/* Spindle Functions */
void SPINDLE_RETRACT_TRAVERSE()
{
    /*! \todo FIXME-- unimplemented */
}

void SET_SPINDLE_MODE(int spindle, double css_max) {
   canon.spindle[spindle].css_maximum = fabs(css_max);
}

template <class MSG=EMC_SPINDLE_ON>
auto SPINDLE_SPEED_(int s, int dir, double speed)
{
    auto emc_spindle_msg = std::make_unique<MSG>();

    flush_segments();
    if (dir != 0)
        canon.spindle[s].dir = dir;
    if (speed != 0)
    	canon.spindle[s].speed = fabs(speed); // interp will never send negative anyway ...

    emc_spindle_msg->spindle = s;
    if(canon.spindle[s].css_maximum) {
        if(canon.lengthUnits == CANON_UNITS_INCHES){
            canon.spindle[s].css_factor = 12 / (2 * M_PI) * canon.spindle[s].speed * TO_EXT_LEN(25.4);
        } else {
            canon.spindle[s].css_factor = 1000 / (2 * M_PI) * canon.spindle[s].speed * TO_EXT_LEN(1);
		}
		emc_spindle_msg->speed = canon.spindle[s].dir * canon.spindle[s].css_maximum;
		emc_spindle_msg->factor = canon.spindle[s].dir * canon.spindle[s].css_factor;
		emc_spindle_msg->xoffset = TO_EXT_LEN(canon.g5xOffset.x + canon.g92Offset.x + canon.toolOffset.tran.x);
    } else {
        emc_spindle_msg->speed = canon.spindle[s].dir * canon.spindle[s].speed;
     //   canon.css_numerator = 0; FIXME: Do we need this?
    }

    return emc_spindle_msg;
}

void START_SPINDLE_CLOCKWISE(int s, int wait_for_atspeed)
{
    auto msg = SPINDLE_SPEED_<>(s, 1, 0);
    msg->wait_for_spindle_at_speed = wait_for_atspeed;
    interp_list.append(std::move(msg));
}

void START_SPINDLE_COUNTERCLOCKWISE(int s, int wait_for_atspeed)
{
    auto msg = SPINDLE_SPEED_<>(s, -1, 0);
    msg->wait_for_spindle_at_speed = wait_for_atspeed;
    interp_list.append(std::move(msg));
}

void SET_SPINDLE_SPEED(int s, double speed_rpm)
{
    interp_list.append(SPINDLE_SPEED_<EMC_SPINDLE_SPEED>(s, 0, speed_rpm));
}

void STOP_SPINDLE_TURNING(int s, int wait_for_atspeed)
{
    auto emc_spindle_off_msg = std::make_unique<EMC_SPINDLE_OFF>();

    flush_segments();
    emc_spindle_off_msg->spindle = s;
    emc_spindle_off_msg->wait_for_spindle_at_speed = wait_for_atspeed;
    interp_list.append(std::move(emc_spindle_off_msg));
    // Added by atp 6/1/18 not sure this is right. There is a problem that the _second_ S word starts the spindle without M3/M4
    canon.spindle[s].dir = 0;
}

void SPINDLE_RETRACT()
{
    /*! \todo FIXME-- unimplemented */
}

void ORIENT_SPINDLE(int s, double orientation, int mode)
{
    auto o = std::make_unique<EMC_SPINDLE_ORIENT>();

    flush_segments();
    o->spindle = s;
    o->orientation = orientation;
    o->mode = mode;
    interp_list.append(std::move(o));
}

void WAIT_SPINDLE_ORIENT_COMPLETE(int s, double timeout)
{
    auto o = std::make_unique<EMC_SPINDLE_WAIT_ORIENT_COMPLETE>();

    flush_segments();
    o->spindle = s;
    o->timeout = timeout;
    interp_list.append(std::move(o));
}

void USE_SPINDLE_FORCE(void)
{
    /*! \todo FIXME-- unimplemented */
}

void LOCK_SPINDLE_Z(void)
{
    /*! \todo FIXME-- unimplemented */
}

void USE_NO_SPINDLE_FORCE(void)
{
    /*! \todo FIXME-- unimplemented */
}

/* Tool Functions */

/* this is called with distances in external (machine) units */
void SET_TOOL_TABLE_ENTRY(int toolno, const EmcPose& offset, double diameter,
                          double frontangle, double backangle, int orientation) {
    auto o = std::make_unique<EMC_TOOL_SET_OFFSET>();
    flush_segments();
    o->toolno = toolno;
    o->offset = offset;
    o->diameter = diameter;
    o->frontangle = frontangle;
    o->backangle = backangle;
    o->orientation = orientation;
    interp_list.append(std::move(o));
}

/*
  EMC has no tool length offset. To implement it, we save it here,
  and apply it when necessary
  */
static void use_tool_length_offset(const EmcPose& offset, const EmcPose *point)
{
    auto set_offset_msg = std::make_unique<EMC_TRAJ_SET_OFFSET>();

    flush_segments();

    /* convert to mm units for internal canonical use */
    canon.toolOffset.tran.x = FROM_PROG_LEN(offset.tran.x);
    canon.toolOffset.tran.y = FROM_PROG_LEN(offset.tran.y);
    canon.toolOffset.tran.z = FROM_PROG_LEN(offset.tran.z);
    canon.toolOffset.a = FROM_PROG_AX(AXIS_A, offset.a);
    canon.toolOffset.b = FROM_PROG_AX(AXIS_B, offset.b);
    canon.toolOffset.c = FROM_PROG_AX(AXIS_C, offset.c);
    canon.toolOffset.u = FROM_PROG_AX(AXIS_U, offset.u);
    canon.toolOffset.v = FROM_PROG_AX(AXIS_V, offset.v);
    canon.toolOffset.w = FROM_PROG_AX(AXIS_W, offset.w);
    kins.memo.valid = false;

    /* append it to interp list so it gets updated at the right time, not at
       read-ahead time */
    set_offset_msg->offset.tran.x = TO_EXT_LEN(canon.toolOffset.tran.x);
    set_offset_msg->offset.tran.y = TO_EXT_LEN(canon.toolOffset.tran.y);
    set_offset_msg->offset.tran.z = TO_EXT_LEN(canon.toolOffset.tran.z);
    set_offset_msg->offset.a = TO_EXT_AX(AXIS_A, canon.toolOffset.a);
    set_offset_msg->offset.b = TO_EXT_AX(AXIS_B, canon.toolOffset.b);
    set_offset_msg->offset.c = TO_EXT_AX(AXIS_C, canon.toolOffset.c);
    set_offset_msg->offset.u = TO_EXT_AX(AXIS_U, canon.toolOffset.u);
    set_offset_msg->offset.v = TO_EXT_AX(AXIS_V, canon.toolOffset.v);
    set_offset_msg->offset.w = TO_EXT_AX(AXIS_W, canon.toolOffset.w);

    set_offset_msg->have_point = (point != nullptr);
    if (point) {
        CANON_POSITION at(*point);
        from_prog(at);
        set_offset_msg->point = to_ext_pose(at);
        // motion keeps the joints and stands on the point, so the next
        // segment starts there and not where the old offset put it
        canonUpdateEndPoint(at);
    }

    for (int s = 0; s < emcStatus->motion.traj.spindles; s++){
        if(canon.spindle[s].css_maximum) {
            SET_SPINDLE_SPEED(s, canon.spindle[s].speed);
        }
    }
    interp_list.append(std::move(set_offset_msg));
}

void USE_TOOL_LENGTH_OFFSET(const EmcPose& offset)
{
    use_tool_length_offset(offset, nullptr);
}

void USE_TOOL_LENGTH_OFFSET(const EmcPose& offset, const EmcPose& point)
{
    use_tool_length_offset(offset, &point);
}

/* CHANGE_TOOL results from M6 */
void CHANGE_TOOL()
{
    auto load_tool_msg = std::make_unique<EMC_TOOL_LOAD>();

    flush_segments();

    /* optional move to tool change position.  This
     * is a mess because we really want a configurable chain
     * of events to happen when a tool change is called for.
     * Since they'll probably involve motion, we can't just
     * do it in HAL.  This is basic support for making one
     * move to a particular coordinate before the tool change
     * is called.  */
    
    if (have_tool_change_position) {
        double vel, acc, x, y, z, a, b, c, u, v, w;

        x = FROM_EXT_LEN(tool_change_position.tran.x);
        y = FROM_EXT_LEN(tool_change_position.tran.y);
        z = FROM_EXT_LEN(tool_change_position.tran.z);
        a = canon.endPoint.a;
        b = canon.endPoint.b;
        c = canon.endPoint.c;
        u = canon.endPoint.u;
        v = canon.endPoint.v;
        w = canon.endPoint.w;

        if (have_tool_change_position > 3) {
            a = FROM_EXT_AX(AXIS_A, tool_change_position.a);
            b = FROM_EXT_AX(AXIS_B, tool_change_position.b);
            c = FROM_EXT_AX(AXIS_C, tool_change_position.c);
        }

        if (have_tool_change_position > 6) {
            u = FROM_EXT_AX(AXIS_U, tool_change_position.u);
            v = FROM_EXT_AX(AXIS_V, tool_change_position.v);
            w = FROM_EXT_AX(AXIS_W, tool_change_position.w);
        }

        VelData veldata = getStraightVelocity(x, y, z, a, b, c, u, v, w);
        AccelData accdata = getStraightAcceleration(x, y, z, a, b, c, u, v, w);
        double jerk = getStraightJerk(x, y, z, a, b, c, u, v, w);
        vel = veldata.vel;
        acc = accdata.acc;
        if (kins_dropped(_tag.fields[GM_FIELD_LINE_NUMBER])) { return; }

        auto linearMoveMsg = std::make_unique<EMC_TRAJ_LINEAR_MOVE>();
        linearMoveMsg->feed_mode = canon.feed_mode;

        linearMoveMsg->end = to_ext_pose(x, y, z, a, b, c, u, v, w);

        linearMoveMsg->vel = linearMoveMsg->ini_maxvel = toExtVel(vel);
        linearMoveMsg->acc = toExtAcc(acc);
        linearMoveMsg->ini_maxjerk = toExtVel(jerk);
        toMotionLength(*linearMoveMsg, getStraightSpan(x, y, z, a, b, c, u, v, w));
        linearMoveMsg->type = EMC_MOTION_TYPE_TOOLCHANGE;
	    linearMoveMsg->feed_mode = 0;
        linearMoveMsg->indexer_jnum = -1;

	    int old_feed_mode = canon.feed_mode;
	    if(canon.feed_mode)
	       STOP_SPEED_FEED_SYNCH();

        if(vel && acc)
            tag_and_send(std::move(linearMoveMsg), _tag);

        if(old_feed_mode)
            START_SPEED_FEED_SYNCH(canon.spindle_num, canon.linearFeedRate, 1);

        canonUpdateEndPoint(x, y, z, a, b, c, u, v, w);
    }

    /* regardless of optional moves above, we'll always send a load tool
       message */
    interp_list.append(std::move(load_tool_msg));
}

/* SELECT_TOOL results from Tn */
void SELECT_TOOL(int tool)
{
    auto prep_for_tool_msg = std::make_unique<EMC_TOOL_PREPARE>();

    prep_for_tool_msg->tool = tool;

    interp_list.append(std::move(prep_for_tool_msg));
}

/* CHANGE_TOOL_NUMBER results from M61 */
void CHANGE_TOOL_NUMBER(int toolno)
{
    auto emc_tool_set_number_msg = std::make_unique<EMC_TOOL_SET_NUMBER>();

    emc_tool_set_number_msg->tool = toolno;

    interp_list.append(std::move(emc_tool_set_number_msg));
}

void RELOAD_TOOLDATA(void)
{
    auto load_tool_table_msg = std::make_unique<EMC_TOOL_LOAD_TOOL_TABLE>();
    interp_list.append(std::move(load_tool_table_msg));
}

/* Misc Functions */

void CLAMP_AXIS(CANON_AXIS /*axis*/)
{
    /*! \todo FIXME-- unimplemented */
}

/*
  The probe file is opened with a hot-comment (PROBEOPEN <filename>),
  and the results of each probed point are written to that file.
  The file is closed with a (PROBECLOSE) comment.
*/

static std::ofstream probefile;

void COMMENT(std::string_view comment)
{
    // nothing need be done here, but you can play tricks with hot comments

    // set RPY orientation for subsequent moves
    if (comment.starts_with("RPY")) {
	// it's RPY <R> <P> <Y>
	std::istringstream args{std::string(comment)};
	std::string word;
	double r, p, y;
	PM_RPY rpy;
	if (args >> word >> r >> p >> y) {
	    // set the new orientation
	    rpy = PM_RPY(r, p, y);
	    quat = rpy;
	} else {
	    // only show the current one
	    rpy = quat;
	}
	printf("rpy = %f %f %f, quat = %f %f %f %f\n",
	       rpy.r, rpy.p, rpy.y, quat.s, quat.x, quat.y, quat.z);
	return;
    }
    // open probe output file
    if (comment.starts_with("PROBEOPEN")) {
	// the name follows PROBEOPEN after white space
	std::string_view name = comment.substr(strlen("PROBEOPEN"));
	while (!name.empty() && isspace((unsigned char)name.front())) {
	    name.remove_prefix(1);
	}
	probefile.close();
	probefile.open(std::string(name));
	if (!probefile) {
	    // pop up a warning message
	    MESSAGE("can't open probe file " + std::string(name));
	}
	return;
    }
    // close probe output file
    if (comment.starts_with("PROBECLOSE")) {
	probefile.close();
	return;
    }

    return;
}

// refers to feed rate
void FEED_OVERRIDE_ENABLE_(int mode)
{
    auto set_fo_enable_msg = std::make_unique<EMC_TRAJ_SET_FO_ENABLE>();
    flush_segments();
    
    set_fo_enable_msg->mode = mode;
    interp_list.append(std::move(set_fo_enable_msg));
}

void DISABLE_FEED_OVERRIDE()
{
    FEED_OVERRIDE_ENABLE_(0);
}

void ENABLE_FEED_OVERRIDE()
{
    FEED_OVERRIDE_ENABLE_(1);
}


//refers to adaptive feed override (HAL input, useful for EDM for example)
void ADAPTIVE_FEED_ENABLE_(int status)
{
    auto emcmotAdaptiveMsg = std::make_unique<EMC_MOTION_ADAPTIVE>();
    flush_segments();

    emcmotAdaptiveMsg->status = status;
    interp_list.append(std::move(emcmotAdaptiveMsg));
}

void DISABLE_ADAPTIVE_FEED()
{
    ADAPTIVE_FEED_ENABLE_(0);
}

void ENABLE_ADAPTIVE_FEED()
{
    ADAPTIVE_FEED_ENABLE_(1);
}

void SPEED_OVERRIDE_(int spindle, int mode)
{
    auto set_so_enable_msg = std::make_unique<EMC_TRAJ_SET_SO_ENABLE>();
    flush_segments();
    
    set_so_enable_msg->mode = mode;
    set_so_enable_msg->spindle = spindle;
    interp_list.append(std::move(set_so_enable_msg));
}
//refers to spindle speed
void DISABLE_SPEED_OVERRIDE(int spindle)
{
    SPEED_OVERRIDE_(spindle, EMC_SO_OVERRIDE_OFF);
}

void ENABLE_SPEED_OVERRIDE(int spindle)
{
    SPEED_OVERRIDE_(spindle, EMC_SO_OVERRIDE_ON);
}

void LOCK_SPEED_OVERRIDE(int spindle)
{
    SPEED_OVERRIDE_(spindle, EMC_SO_OVERRIDE_LOCK);
}

void FEED_HOLD_(int mode)
{
    auto set_feed_hold_msg = std::make_unique<EMC_TRAJ_SET_FH_ENABLE>();
    flush_segments();

    set_feed_hold_msg->mode = mode;
    interp_list.append(std::move(set_feed_hold_msg));
}
void ENABLE_FEED_HOLD()
{
    FEED_HOLD_(1);
}

void DISABLE_FEED_HOLD()
{
    FEED_HOLD_(0);
}

template <typename T, bool flush_segments_ = true>
void SIMPLE_COMMAND_()
{
    if (flush_segments_)
        flush_segments();

    interp_list.append(std::make_unique<T>());
}

void FLOOD_OFF()
{
    SIMPLE_COMMAND_<EMC_COOLANT_FLOOD_OFF>();
}

void FLOOD_ON()
{
    SIMPLE_COMMAND_<EMC_COOLANT_FLOOD_ON>();
}

void MESSAGE(std::string_view s)
{
    auto operator_display_msg = std::make_unique<EMC_OPERATOR_DISPLAY>();

    flush_segments();
    const size_t n = std::min(s.size(), size_t(LINELEN - 1));
    s.copy(operator_display_msg->display, n);
    operator_display_msg->display[n] = 0;
    interp_list.append(std::move(operator_display_msg));
}

static std::ofstream logfile;

void LOG(std::string_view s) {
    flush_segments();
    if(logfile.is_open()) logfile << s << std::endl;
    std::cerr << "LOG(" << s << ")\n";
}

static void log_open(std::string_view name, std::ios::openmode mode, const char *what) {
    logfile.close();
    logfile.clear();
    logfile.open(std::string(name), mode);
    std::cerr << what << "(" << name << ") -> " << (logfile ? "open" : "failed") << "\n";
}

void LOGOPEN(std::string_view name) {
    log_open(name, std::ios::out | std::ios::trunc, "LOGOPEN");
}

void LOGAPPEND(std::string_view name) {
    log_open(name, std::ios::out | std::ios::app, "LOGAPPEND");
}


void LOGCLOSE() {
    logfile.close();
    fprintf(stderr, "LOGCLOSE()\n");
}

void MIST_OFF()
{
    SIMPLE_COMMAND_<EMC_COOLANT_MIST_OFF>();
}

void MIST_ON()
{
    SIMPLE_COMMAND_<EMC_COOLANT_MIST_ON>();
}

void PALLET_SHUTTLE()
{
    /*! \todo FIXME-- unimplemented */
}

void TURN_PROBE_OFF()
{
    // don't do anything-- this is called when the probing is done
}

void TURN_PROBE_ON()
{
    SIMPLE_COMMAND_<EMC_TRAJ_CLEAR_PROBE_TRIPPED_FLAG, false>();
}

void UNCLAMP_AXIS(CANON_AXIS /*axis*/)
{
    /*! \todo FIXME-- unimplemented */
}

/* Program Functions */

void PROGRAM_STOP()
{
    /* 
       implement this as a pause. A resume will cause motion to proceed. */
    SIMPLE_COMMAND_<EMC_TASK_PLAN_PAUSE>();
}

void SET_BLOCK_DELETE(bool state)
{
    canon.block_delete = state; //state == ON, means we don't interpret lines starting with "/"
}

bool GET_BLOCK_DELETE()
{
    return canon.block_delete; //state == ON, means we  don't interpret lines starting with "/"
}


void SET_OPTIONAL_PROGRAM_STOP(bool state)
{
    canon.optional_program_stop = state; //state == ON, means we stop
}

bool GET_OPTIONAL_PROGRAM_STOP()
{
    return canon.optional_program_stop; //state == ON, means we stop
}

void OPTIONAL_PROGRAM_STOP()
{
    SIMPLE_COMMAND_<EMC_TASK_PLAN_OPTIONAL_STOP>();
}

void PROGRAM_END()
{
    flush_segments();
    SIMPLE_COMMAND_<EMC_TASK_PLAN_END, false>();
}

EmcPose GET_EXTERNAL_TOOL_LENGTH_OFFSET()
{
    EmcPose off;
    off.tran.x = TO_PROG_LEN(canon.toolOffset.tran.x);
    off.tran.y = TO_PROG_LEN(canon.toolOffset.tran.y);
    off.tran.z = TO_PROG_LEN(canon.toolOffset.tran.z);
    off.a = TO_PROG_AX(AXIS_A, canon.toolOffset.a);
    off.b = TO_PROG_AX(AXIS_B, canon.toolOffset.b);
    off.c = TO_PROG_AX(AXIS_C, canon.toolOffset.c);
    off.u = TO_PROG_AX(AXIS_U, canon.toolOffset.u);
    off.v = TO_PROG_AX(AXIS_V, canon.toolOffset.v);
    off.w = TO_PROG_AX(AXIS_W, canon.toolOffset.w);
    return off;
}

/*
  INIT_CANON()
  Initialize canonical local variables to defaults
  */
// task exits without unloading this library: a HAL component left
// behind outlives task, and the shutdown waits for it; the interpreter
// has freed its module by now
void EXIT_CANON()
{
    if (kins.ctx) {
        kinematicsUserFree(kins.ctx);
        kins.ctx = NULL;
    }
    if (khal.comp_id >= 0) {
        hal_exit(khal.comp_id);
        khal.comp_id = -1;
    }
    kins.tried = khal.tried = false;
}

void INIT_CANON()
{
    double units;

    chained_points.clear();
    refusal.pending = false;

    // initialize locals to original values
    canon.xy_rotation = 0.0;
    canon.yz_rotation = 0.0;
    canon.zx_rotation = 0.0;
    for (int i = 0; i < 9; i++) { canon.g5xRotation[i] = (i % 4 == 0) ? 1.0 : 0.0; }
    canon.g68Offset[0] = canon.g68Offset[1] = canon.g68Offset[2] = 0.0;
    for (int i = 0; i < 9; i++) { canon.g68Rotation[i] = (i % 4 == 0) ? 1.0 : 0.0; }
    canon.g68Active = 0;
    canon.rotary_unlock_for_traverse = -1;
    canon.feed_mode = 0;
    canon.g5xOffset.x = 0.0;
    canon.g5xOffset.y = 0.0;
    canon.g5xOffset.z = 0.0;
    canon.g5xOffset.a = 0.0;
    canon.g5xOffset.b = 0.0;
    canon.g5xOffset.c = 0.0;
    canon.g5xOffset.u = 0.0;
    canon.g5xOffset.v = 0.0;
    canon.g5xOffset.w = 0.0;
    canon.g92Offset.x = 0.0;
    canon.g92Offset.y = 0.0;
    canon.g92Offset.z = 0.0;
    canon.g92Offset.a = 0.0;
    canon.g92Offset.b = 0.0;
    canon.g92Offset.c = 0.0;
    canon.g92Offset.u = 0.0;
    canon.g92Offset.v = 0.0;
    canon.g92Offset.w = 0.0;
    SELECT_PLANE(CANON_PLANE::XY);
    canonUpdateEndPoint(0, 0, 0, 0, 0, 0, 0, 0, 0);
    SET_NAIVECAM_TOLERANCE(0);
    for (int s = 0; s < EMCMOT_MAX_SPINDLES; s++) {
        canon.spindle[s].speed = 0.0;
        canon.spindle[s].synched = 0;
    }
    canon.optional_program_stop = ON; //set enabled by default (previous EMC behaviour)
    canon.block_delete = ON; //set enabled by default (previous EMC behaviour)
    canon.cartesian_move = 0;
    canon.angular_move = 0;
    canon.linearFeedRate = 0.0;
    canon.angularFeedRate = 0.0;
    ZERO_EMC_POSE(canon.toolOffset);
    kins.type = -1;
    kins.memo.valid = false;

    {
        std::string err;
        linuxcnc::IniFile ini(emc_inifile);
        if (axisKindsRead(ini, &kinds, &err)) {
            log_error("{}\n", err);
        }
    }

    /* 
       to set the units, note that GET_EXTERNAL_LENGTH_UNITS() returns
       traj->linearUnits, which is already set from the INI file in
       iniTraj(). This is a floating point number, in user units per mm. We
       can compare this against known values and set the symbolic values
       accordingly. If it doesn't match, we have an error. */
    units = GET_EXTERNAL_LENGTH_UNITS();
    if (fabs(units - 1.0 / 25.4) < 1.0e-3) {
	canon.lengthUnits = CANON_UNITS_INCHES;
    } else if (fabs(units - 1.0) < 1.0e-3) {
	canon.lengthUnits = CANON_UNITS_MM;
    } else {
	CANON_ERROR
	    ("non-standard length units, setting interpreter to mm");
	canon.lengthUnits = CANON_UNITS_MM;
    }
    /* Set blending tolerance default depending on units machine is based on*/
    if (canon.lengthUnits == CANON_UNITS_INCHES) {
        SET_MOTION_CONTROL_MODE(CANON_CONTINUOUS, .001);
    } else {
        SET_MOTION_CONTROL_MODE(CANON_CONTINUOUS,  .001 * MM_PER_INCH);
    }
}

/* Sends error message */
void CANON_ERROR(std::string_view message)
{
    auto operator_error_msg = std::make_unique<EMC_OPERATOR_ERROR>();

    flush_segments();

    const size_t n = std::min(message.size(), sizeof(operator_error_msg->error) - 1);
    message.copy(operator_error_msg->error, n);
    operator_error_msg->error[n] = 0;

    interp_list.append(std::move(operator_error_msg));
}

// Tool table data is always in machine units.
CANON_TOOL_TABLE GET_EXTERNAL_TOOL(int toolno)
{
    if (!task_methods || !task_methods->tools) {
        return tooldata_entry_init();
    }
    return task_methods->tools->get_tool(toolno);
}

CANON_POSITION GET_EXTERNAL_POSITION()
{
    CANON_POSITION position;
    EmcPose pos;

    drop_segments();

    pos = emcStatus->motion.traj.position;

    if (GET_EXTERNAL_OFFSET_APPLIED() ) {
        EmcPose eoffset = GET_EXTERNAL_OFFSETS();
        pos.tran.x -= eoffset.tran.x;
        pos.tran.y -= eoffset.tran.y;
        pos.tran.z -= eoffset.tran.z;
        pos.a      -= eoffset.a;
        pos.b      -= eoffset.b;
        pos.c      -= eoffset.c;
        pos.u      -= eoffset.u;
        pos.v      -= eoffset.v;
        pos.w      -= eoffset.w;
    }

    // first update internal record of last position
    canonUpdateEndPoint(FROM_EXT_LEN(pos.tran.x), FROM_EXT_LEN(pos.tran.y), FROM_EXT_LEN(pos.tran.z),
                        FROM_EXT_AX(AXIS_A, pos.a), FROM_EXT_AX(AXIS_B, pos.b), FROM_EXT_AX(AXIS_C, pos.c),
                        FROM_EXT_AX(AXIS_U, pos.u), FROM_EXT_AX(AXIS_V, pos.v), FROM_EXT_AX(AXIS_W, pos.w));

    // now calculate position in program units, for interpreter
    position = unoffset_and_unrotate_pos(canon.endPoint);
    to_prog(position);

    return position;
}

CANON_POSITION GET_EXTERNAL_PROBE_POSITION()
{
    CANON_POSITION position;
    EmcPose pos;
    static CANON_POSITION last_probed_position;

    flush_segments();

    pos = emcStatus->motion.traj.probedPosition;

    // first update internal record of last position
    pos.tran.x = FROM_EXT_LEN(pos.tran.x);
    pos.tran.y = FROM_EXT_LEN(pos.tran.y);
    pos.tran.z = FROM_EXT_LEN(pos.tran.z);

    pos.a = FROM_EXT_AX(AXIS_A, pos.a);
    pos.b = FROM_EXT_AX(AXIS_B, pos.b);
    pos.c = FROM_EXT_AX(AXIS_C, pos.c);

    pos.u = FROM_EXT_AX(AXIS_U, pos.u);
    pos.v = FROM_EXT_AX(AXIS_V, pos.v);
    pos.w = FROM_EXT_AX(AXIS_W, pos.w);

    // now calculate position in program units, for interpreter
    position = unoffset_and_unrotate_pos(pos);
    to_prog(position);

    if (probefile.is_open()) {
	if (last_probed_position != position) {
	    probefile << fmt::format("{:f} {:f} {:f} {:f} {:f} {:f} {:f} {:f} {:f}\n",
                    position.x, position.y, position.z,
                    position.a, position.b, position.c,
                    position.u, position.v, position.w);
	    last_probed_position = position;
	}
    }

    return position;
}

int GET_EXTERNAL_PROBE_TRIPPED_VALUE()
{
    return emcStatus->motion.traj.probe_tripped;
}

double GET_EXTERNAL_PROBE_VALUE()
{
    // only for analog non-contact probe, so force a 0
    return 0.0;
}

// feed rate wanted is in program units per minute
double GET_EXTERNAL_FEED_RATE()
{
    double feed;

    if (canon.feed_mode) {
        // We're in G95 "Units per Revolution" mode, so linearFeedRate
        // is the FPR and we should just return it, unchanged.
        feed = canon.linearFeedRate;
    } else {
        // We're in G94 "Units per Minute" mode so unhork linearFeedRate
        // before returning it, by converting from internal to program
        // units, and from "per second" to "per minute".
        feed = TO_PROG_LEN(canon.linearFeedRate);
        feed *= 60.0;
    }

    return feed;
}

// maximum velocity of one axis, in program units per minute
double GET_EXTERNAL_AXIS_MAX_VELOCITY(int axis)
{
    if (axis < 0 || axis > 8 || !axis_valid(axis)) {
	return 0.0;
    }

    double vel = emcAxisGetMaxVelocity(axis);

    return TO_PROG_AX(axis, FROM_EXT_AX(axis, vel)) * 60.0;
}

double GET_EXTERNAL_SPINDLE_MAX_VELOCITY(int spindle)
{
    if (spindle < 0 || spindle >= emcStatus->motion.traj.spindles) {
	return 0.0;
    }

    double rpm = emcSpindleGetMaxVelocity(spindle);

    /* the ini default when MAX_FORWARD_VELOCITY is absent is a stand-in for
       "no limit", not a speed anyone can reach */
    if (rpm <= 0.0 || rpm >= 1e30) {
	return 0.0;
    }
    return rpm;
}

// traverse rate wanted is in program units per minute
double GET_EXTERNAL_TRAVERSE_RATE()
{
    double traverse;

    // convert from external to program units
    traverse =
	TO_PROG_LEN(FROM_EXT_LEN(emcStatus->motion.traj.maxVelocity));

    // now convert from per-sec to per-minute
    traverse *= 60.0;

    return traverse;
}

double GET_EXTERNAL_LENGTH_UNITS(void)
{
    double u;

    u = emcStatus->motion.traj.linearUnits;

    if (u == 0) {
	CANON_ERROR("external length units are zero");
	return 1.0;
    } else {
	return u;
    }
}

double GET_EXTERNAL_ANGLE_UNITS(void)
{
    double u;

    u = emcStatus->motion.traj.angularUnits;

    if (u == 0) {
	CANON_ERROR("external angle units are zero");
	return 1.0;
    } else {
	return u;
    }
}

int GET_EXTERNAL_MIST()
{
    return emcStatus->io.coolant.mist;
}

int GET_EXTERNAL_FLOOD()
{
    return emcStatus->io.coolant.flood;
}

double GET_EXTERNAL_SPEED(int spindle)
{
    // speed is in RPMs everywhere
    return canon.spindle[spindle].speed;
}

CANON_DIRECTION GET_EXTERNAL_SPINDLE(int spindle)
{
    if (emcStatus->motion.spindle[spindle].speed == 0) {
	return CANON_STOPPED;
    }

    if (emcStatus->motion.spindle[spindle].speed >= 0.0) {
	return CANON_CLOCKWISE;
    }

    return CANON_COUNTERCLOCKWISE;
}

static std::string _parameter_file_name;

void SET_PARAMETER_FILE_NAME(std::string_view name)
{
    _parameter_file_name = name;
}

std::string GET_EXTERNAL_PARAMETER_FILE_NAME()
{
    return _parameter_file_name;
}

int GET_EXTERNAL_JOINT_POSITIONS(double *joints, int max)
{
    int n = emcStatus->motion.traj.joints;

    if (n > max) { n = max; }
    for (int i = 0; i < n; i++) {
        joints[i] = emcStatus->motion.joint[i].output;
    }
    return n;
}

CANON_MOTION_MODE GET_EXTERNAL_MOTION_CONTROL_MODE()
{
    return canon.motionMode;
}

int GET_EXTERNAL_KINS_TYPE()
{
    // motion publishes the kinematics it is actually running, which is
    // not necessarily the one G-code last asked for: an abort can drop a
    // queued switch, and the motion.switchkins-type pin can select one
    // without the interpreter seeing it.  The interpreter asks when it
    // synchs to the machine; canon's own idea of the type goes with it
    kins.type = -1;
    kins.memo.valid = false;
    return emcStatus->motion.traj.switchkins_type;
}

int GET_EXTERNAL_KINS_TYPE_FLAGS(int ktype)
{
    // as the kinematics module declares it, through motion's status;
    // -1 for a type it does not provide
    if (ktype < 0 || ktype >= SWITCHKINS_MAX_TYPES) return -1;
    return emcStatus->motion.traj.switchkins_flags[ktype];
}

int GET_EXTERNAL_G68_FRAME(double origin[3], double rotation[9])
{
    // status follows the executed commands, canon the read ahead; the
    // plane is only usable if the read ahead left the coordinate system it
    // sits on where the machine has it
    EmcPose g5x = to_ext_pose(canon.g5xOffset), g92 = to_ext_pose(canon.g92Offset);
    const EmcPose &sg5x = emcStatus->task.g5x_offset, &sg92 = emcStatus->task.g92_offset;

    if (!emcStatus->task.g68_active) return 0;
    if (fabs(g5x.tran.x - sg5x.tran.x) > 1e-9 || fabs(g5x.tran.y - sg5x.tran.y) > 1e-9
        || fabs(g5x.tran.z - sg5x.tran.z) > 1e-9 || fabs(g92.tran.x - sg92.tran.x) > 1e-9
        || fabs(g92.tran.y - sg92.tran.y) > 1e-9 || fabs(g92.tran.z - sg92.tran.z) > 1e-9
        || fabs(canon.xy_rotation - emcStatus->task.rotation_xy) > 1e-9
        || fabs(canon.yz_rotation - emcStatus->task.rotation_yz) > 1e-9
        || fabs(canon.zx_rotation - emcStatus->task.rotation_zx) > 1e-9) return 0;
    origin[0] = TO_PROG_LEN(FROM_EXT_LEN(emcStatus->task.g68_offset.tran.x));
    origin[1] = TO_PROG_LEN(FROM_EXT_LEN(emcStatus->task.g68_offset.tran.y));
    origin[2] = TO_PROG_LEN(FROM_EXT_LEN(emcStatus->task.g68_offset.tran.z));
    for (int i = 0; i < 9; i++) { rotation[i] = emcStatus->task.g68_rotation[i]; }
    return 1;
}

int GET_EXTERNAL_G68_KINS_FRAME(double shift[3], double rotation[9])
{
    shift[0] = emcStatus->task.g68_kins_offset.tran.x;
    shift[1] = emcStatus->task.g68_kins_offset.tran.y;
    shift[2] = emcStatus->task.g68_kins_offset.tran.z;
    for (int i = 0; i < 9; i++) { rotation[i] = emcStatus->task.g68_kins_rotation[i]; }
    return 1;
}

bool GET_EXTERNAL_KINEMATICS_IDENTITY()
{
    return emcStatus->motion.traj.kinematics_type == KINEMATICS_IDENTITY;
}

double GET_EXTERNAL_MOTION_CONTROL_TOLERANCE()
{
    return TO_PROG_LEN(canon.motionTolerance);
}

double GET_EXTERNAL_MOTION_CONTROL_NAIVECAM_TOLERANCE()
{
    return TO_PROG_LEN(canon.naivecamTolerance);
}


CANON_UNITS GET_EXTERNAL_LENGTH_UNIT_TYPE()
{
    return canon.lengthUnits;
}

int GET_EXTERNAL_QUEUE_EMPTY(void)
{
    flush_segments();

    return emcStatus->motion.traj.queue == 0 ? 1 : 0;
}

int GET_EXTERNAL_TOOL_IN_SPINDLE()
{
    return emcStatus->io.tool.toolInSpindle;
}

// The tool the changer has prepared after a T word, -1 if it is idle
// (because no T word has run, or because an M6 tool change has completed).
int GET_EXTERNAL_SELECTED_TOOL()
{
    return emcStatus->io.tool.toolPrepped;
}

int GET_EXTERNAL_TC_FAULT()
{
    return emcStatus->io.fault;
}

int GET_EXTERNAL_TC_REASON()
{
    return emcStatus->io.reason;
}

int GET_EXTERNAL_FEED_OVERRIDE_ENABLE()
{
    return emcStatus->motion.traj.feed_override_enabled;
}

int GET_EXTERNAL_SPINDLE_OVERRIDE_ENABLE(int spindle)
{
    return emcStatus->motion.spindle[spindle].spindle_override_enabled;
}

int GET_EXTERNAL_ADAPTIVE_FEED_ENABLE()
{
    return emcStatus->motion.traj.adaptive_feed_enabled;
}

int GET_EXTERNAL_FEED_HOLD_ENABLE()
{
    return emcStatus->motion.traj.feed_hold_enabled;
}

int GET_EXTERNAL_AXIS_MASK() {
    return emcStatus->motion.traj.axis_mask;
}

int GET_EXTERNAL_OFFSET_APPLIED(void) {
    return emcGetExternalOffsetApplied();
}

EmcPose GET_EXTERNAL_OFFSETS() {
    return emcGetExternalOffsets();
}

CANON_PLANE GET_EXTERNAL_PLANE()
{
    return canon.activePlane;
}

/* returns current value of the digital input selected by index.*/
int GET_EXTERNAL_DIGITAL_INPUT(int index, int /*def*/)
{
    if ((index < 0) || (index >= EMCMOT_MAX_DIO))
	return -1;

    if (emcStatus->task.input_timeout == 1)
	return -1;

#ifdef INPUT_DEBUG
    printf("GET_EXTERNAL_DIGITAL_INPUT called\n di[%d]=%d \n timeout=%d \n",index,emcStatus->motion.synch_di[index],emcStatus->task.input_timeout);
#endif
    return (emcStatus->motion.synch_di[index] != 0) ? 1 : 0;
}

double GET_EXTERNAL_ANALOG_INPUT(int index, double /*def*/)
{
/* returns current value of the analog input selected by index.*/
#ifdef INPUT_DEBUG
    printf("GET_EXTERNAL_ANALOG_INPUT called\n ai[%d]=%g \n timeout=%d \n",index,emcStatus->motion.analog_input[index],emcStatus->task.input_timeout);
#endif
    if ((index < 0) || (index >= EMCMOT_MAX_AIO))
	return -1;

    if (emcStatus->task.input_timeout == 1)
	return -1;

    return emcStatus->motion.analog_input[index];
}


USER_DEFINED_FUNCTION_TYPE USER_DEFINED_FUNCTION[USER_DEFINED_FUNCTION_NUM]
    = { NULL };

int USER_DEFINED_FUNCTION_ADD(USER_DEFINED_FUNCTION_TYPE func, int num)
{
    if (num < 0 || num >= USER_DEFINED_FUNCTION_NUM) {
	return -1;
    }

    USER_DEFINED_FUNCTION[num] = func;

    return 0;
}

void MOTION_OUTPUT_BIT_(int index, int start, int end, int now)
{
    auto dout_msg = std::make_unique<EMC_MOTION_SET_DOUT>();

    flush_segments();

    dout_msg->index = index;
    dout_msg->start = start;
    dout_msg->end = end;
    dout_msg->now = now;

    interp_list.append(std::move(dout_msg));

    return;
}

/*! \function SET_MOTION_OUTPUT_BIT

  sets a DIO pin
  this message goes to task, then to motion which sets the DIO 
  when the first motion starts.
  The pin gets set with value 1 at the begin of motion, and stays 1 at the end of motion
  (this behaviour can be changed if needed)
  
  warning: setting more then one for a motion segment will clear out the previous ones 
  (the TP doesn't implement a queue of these), 
  use SET_AUX_OUTPUT_BIT instead, that allows to set the value right away
*/
void SET_MOTION_OUTPUT_BIT(int index)
{
    MOTION_OUTPUT_BIT_(index, 
                       1,       // startvalue = 1
                       1,       // endvalue = 1, means it doesn't get reset after current motion
                       0);      // not immediate, but synched with motion (goes to the TP)
}

/*! \function CLEAR_MOTION_OUTPUT_BIT

  clears a DIO pin
  this message goes to task, then to motion which clears the DIO 
  when the first motion starts.
  The pin gets set with value 0 at the begin of motion, and stays 0 at the end of motion
  (this behaviour can be changed if needed)
  
  warning: setting more then one for a motion segment will clear out the previous ones 
  (the TP doesn't implement a queue of these), 
  use CLEAR_AUX_OUTPUT_BIT instead, that allows to set the value right away
*/
void CLEAR_MOTION_OUTPUT_BIT(int index)
{
    MOTION_OUTPUT_BIT_(index,
                       0,       // startvalue = 1
                       0,       // endvalue = 0, means it stays 0 after current motion
                       0);      // not immediate, but synched with motion (goes to the TP)
}

/*! \function SET_AUX_OUTPUT_BIT

  sets a DIO pin
  this message goes to task, then to motion which sets the DIO 
  right away.
  The pin gets set with value 1 at the begin of motion, and stays 1 at the end of motion
  (this behaviour can be changed if needed)
  you can use any number of these, as the effect is immediate  
*/
void SET_AUX_OUTPUT_BIT(int index)
{
    MOTION_OUTPUT_BIT_(index,
                       1,       // startvalue = 1
                       1,       // endvalue = 1, means it doesn't get reset after current motion
                       1);      // immediate, we don't care about syncing for AUX
}

/*! \function CLEAR_AUX_OUTPUT_BIT

  clears a DIO pin
  this message goes to task, then to motion which clears the DIO 
  right away.
  The pin gets set with value 0 at the begin of motion, and stays 0 at the end of motion
  (this behaviour can be changed if needed)
  you can use any number of these, as the effect is immediate  
*/
void CLEAR_AUX_OUTPUT_BIT(int index)
{
    MOTION_OUTPUT_BIT_(index,
                       0,       // startvalue = 1
                       0,       // endvalue = 0, means it stays 0 after current motion
                       1);      // immediate, we don't care about syncing for AUX
}

void MOTION_OUTPUT_VALUE_(int index, double start, double end, int now)
{
    auto aout_msg = std::make_unique<EMC_MOTION_SET_AOUT>();

    flush_segments();

    aout_msg->index = index;
    aout_msg->start = start;
    aout_msg->end = end;
    aout_msg->now = now;

    interp_list.append(std::move(aout_msg));
}

/*! \function SET_MOTION_OUTPUT_VALUE

  sets a AIO value, not used by the RS274 Interp,
  not fully implemented in the motion controller either
*/
void SET_MOTION_OUTPUT_VALUE(int index, double value)
{
    MOTION_OUTPUT_VALUE_(index,     // which output
                         value,     // start value
                         value,     // end value
                        0);         // immediate=1, or synched when motion start=0
}

/*! \function SET_AUX_OUTPUT_VALUE

  sets a AIO value, not used by the RS274 Interp,
  not fully implemented in the motion controller either
*/
void SET_AUX_OUTPUT_VALUE(int index, double value)
{
    MOTION_OUTPUT_VALUE_(index,     // which output
                         value,     // start value
                         value,	    // end value
                         1);        // immediate=1, or synched when motion start=0
}

/*! \function WAIT
   program execution and interpreting is stopped until the input selected by 
   index changed to the needed state (specified by wait_type).
   Return value: either wait_type if timeout didn't occur, or -1 otherwise. */

int WAIT(int index, /* index of the motion exported input */
         int input_type, /*DIGITAL_INPUT or ANALOG_INPUT */
	 int wait_type,  /* 0 - immediate, 1 - rise, 2 - fall, 3 - be high, 4 - be low */
	 double timeout) /* time to wait [in seconds], if the input didn't change the value -1 is returned */
{
    if (input_type == DIGITAL_INPUT) {
        if ((index < 0) || (index >= EMCMOT_MAX_DIO))
	    return -1;
    } else if (input_type == ANALOG_INPUT) {
        if ((index < 0) || (index >= EMCMOT_MAX_AIO))
	    return -1;
    }

    auto wait_msg = std::make_unique<EMC_AUX_INPUT_WAIT>();
 
    flush_segments();
 
    wait_msg->index = index;
    wait_msg->input_type = input_type;
    wait_msg->wait_type = wait_type;
    wait_msg->timeout = timeout;
 
    interp_list.append(std::move(wait_msg));
    return 0;
}

int UNLOCK_ROTARY(int line_number, int joint_num)
{
    auto m = std::make_unique<EMC_TRAJ_LINEAR_MOVE>();

    // first, set up a zero length move to interrupt blending and get to final position
    m->type = EMC_MOTION_TYPE_TRAVERSE;
    m->feed_mode = 0;
    m->end = to_ext_pose(canon.endPoint.x, canon.endPoint.y, canon.endPoint.z,
                         canon.endPoint.a, canon.endPoint.b, canon.endPoint.c,
                         canon.endPoint.u, canon.endPoint.v, canon.endPoint.w);
    m->vel = m->acc = 1; // nonzero but otherwise doesn't matter
    m->indexer_jnum = -1;

    // issue it
    int old_feed_mode = canon.feed_mode;
    if(canon.feed_mode)
	STOP_SPEED_FEED_SYNCH();
    interp_list.set_line_number(line_number);
    interp_list.append(std::move(m));
    
    // no need to update endpoint
    if(old_feed_mode)
	START_SPEED_FEED_SYNCH(canon.spindle_num, canon.linearFeedRate, 1);

    // now, the next move is the real indexing move, so be ready
    canon.rotary_unlock_for_traverse = joint_num;
    return 0;
}

int LOCK_ROTARY(int /*line_number*/, int /*joint_num*/) {
    canon.rotary_unlock_for_traverse = -1;
    return 0;
}

