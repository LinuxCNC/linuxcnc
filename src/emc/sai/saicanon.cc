/********************************************************************
* Description: saicanon.cc
*
* This file contains two sets of functions:
* 1. functions for the interpreter to call to tell the rest of the world to
* do something. These all return nothing.
* 2. functions for the interpreter to call to get information from the rest
* of the world. These all return some type of information.
* These functions implement the interface between the RS274NGC interpreter
* and some external environment.
*
* This version of canon.cc also includes a third set of stuff: a dummy
* model of the external world. The dummy model is used by the second set
* of interface functions.
*
* Modification history:
*
* 22-Mar-2004  FMP added USER_DEFINED_FUNCTION(), SET_MOTION_OUTPUT_BIT()
* and related
* 16-Mar-2004  FMP added SYSTEM()
* Early March 2007 MGS adapted this to emc2
*
*   Derived from a work by Tom Kramer
*
* Author:
* License: GPL Version 2
* System: Linux
*
* Copyright (c) 2007 All rights reserved.
*
* Last change:
********************************************************************/

#include "saicanon.hh"

#include <rs274ngc/rs274ngc.hh>
#include "rs274ngc/rs274ngc_interp.hh"
#include <math.h>
#include <string.h>
#include <stdarg.h>
#include <stdlib.h>
#include <errno.h>
#include <algorithm>
#include <fmt/format.h>

#define UNEXPECTED_MSG fmt::print(stderr, "UNEXPECTED {} {}\n", __FILE__, __LINE__);

StandaloneInterpInternals _sai = StandaloneInterpInternals();

std::string        _parameter_file_name;

/* where to print */
FILE * _outfile = stdout;      /* where to print, set in main */
static bool fo_enable=true, so_enable=true;

/************************************************************************/

/* Canonical "Do it" functions

This is a set of dummy definitions for the canonical machining functions
given in canon.hh. These functions just print themselves and, if necessary,
update the dummy world model. On each output line is printed:
1. an output line number (sequential, starting with 1).
2. an input line number read from the input (or ... if not provided).
3. a printed representation of the function call which was made.

If an interpreter which makes these calls is compiled with this set of
definitions, it can be used as a translator by redirecting output from
stdout to a file.

*/

//extern void rs274ngc_line_text(char * line_text, int max_size);
extern InterpBase *pinterp;

void print_nc_line_number()
{
  // the first 255 characters, as the 256-byte buffer this read into held
  const std::string text = pinterp->line_text().substr(0, 255);
  size_t k = text.find_first_not_of("\t /");
  if (k == std::string::npos)
    k = text.size();
  if (k < text.size() && (text[k] == 'n' || text[k] == 'N'))
    {
      fputc('N', _outfile);
      int m = 0;
      for (k++; k < text.size() && text[k] >= '0' && text[k] <= '9'; k++, m++)
        fputc(text[k], _outfile);
      for (; m < 6; m++)
        fputc(' ', _outfile);
    }
  else
    fprintf(_outfile, "N..... ");
}

#define ECHO_WITH_ARGS(fmt, ...) PRINT("{}(" fmt ")\n", __FUNCTION__, ##__VA_ARGS__)

#define PRINT(control, ...) do \
{ \
    fmt::print(_outfile, "{:5d} ", _sai._line_number++); \
    print_nc_line_number(); \
    fmt::print(_outfile, control, ##__VA_ARGS__); \
} while (false)

/* Representation */

static void rotate(double &x, double &y, double degrees) {
  double t = degrees * M_PI / 180.0;
  double xx = x * cos(t) - y * sin(t);
  y = x * sin(t) + y * cos(t);
  x = xx;
}

/* Changing the work plane, G92, the XY rotation, G5x or the tool offset does
   not move the machine, so the program position has to change instead. These
   two take the program position to the machine and back, in the same order
   as in emccanon.cc. */
struct Point { double x, y, z; };

static Point machine_position() {
  const double *r = _sai._g68_rotation;
  double px = _sai._program_position_x;
  double py = _sai._program_position_y;
  double pz = _sai._program_position_z;
  double x = r[0]*px + r[1]*py + r[2]*pz + _sai._g68_x + _sai._g92_x;
  double y = r[3]*px + r[4]*py + r[5]*pz + _sai._g68_y + _sai._g92_y;
  double z = r[6]*px + r[7]*py + r[8]*pz + _sai._g68_z + _sai._g92_z;
  rotate(x, y, _sai._xy_rotation);
  return Point{x + _sai._g5x_x + _sai._tool_offset.tran.x,
               y + _sai._g5x_y + _sai._tool_offset.tran.y,
               z + _sai._g5x_z + _sai._tool_offset.tran.z};
}

static void stay_at(const Point &machine) {
  const double *r = _sai._g68_rotation;
  double x = machine.x - _sai._tool_offset.tran.x - _sai._g5x_x;
  double y = machine.y - _sai._tool_offset.tran.y - _sai._g5x_y;
  double z = machine.z - _sai._tool_offset.tran.z - _sai._g5x_z;
  rotate(x, y, -_sai._xy_rotation);
  x -= _sai._g92_x + _sai._g68_x;
  y -= _sai._g92_y + _sai._g68_y;
  z -= _sai._g92_z + _sai._g68_z;
  _sai._program_position_x = r[0]*x + r[3]*y + r[6]*z;
  _sai._program_position_y = r[1]*x + r[4]*y + r[7]*z;
  _sai._program_position_z = r[2]*x + r[5]*y + r[8]*z;
}

void SET_XY_ROTATION(double t) {
  ECHO_WITH_ARGS("{:.4f}", t);
  Point machine = machine_position();
  _sai._xy_rotation = t;
  stay_at(machine);
}

void HOME_CYCLE(void) { ECHO_WITH_ARGS(""); }
void HOME_CYCLE_JOINT(int joint) { ECHO_WITH_ARGS("{}", joint); }

void SET_G68_FRAME(double x, double y, double z,
                   const double rotation[9], int active) {
  ECHO_WITH_ARGS("{:.4f}, {:.4f}, {:.4f}, "
                 "[{:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}], {}",
                 x, y, z,
                 rotation[0], rotation[1], rotation[2],
                 rotation[3], rotation[4], rotation[5],
                 rotation[6], rotation[7], rotation[8], active);
  Point machine = machine_position();
  _sai._g68_x = x;
  _sai._g68_y = y;
  _sai._g68_z = z;
  std::copy_n(rotation, 9, _sai._g68_rotation);
  stay_at(machine);
}

void SET_G5X_OFFSET(int index,
                    double x, double y, double z,
                    double a, double b, double c,
                    double /*u*/, double /*v*/, double /*w*/) {

  ECHO_WITH_ARGS("{}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}",
          index, x, y, z, a, b, c);
  Point machine = machine_position();
  _sai._program_position_a = _sai._program_position_a + _sai._g5x_a - a;/*AA*/
  _sai._program_position_b = _sai._program_position_b + _sai._g5x_b - b;/*BB*/
  _sai._program_position_c = _sai._program_position_c + _sai._g5x_c - c;/*CC*/

  _sai._g5x_x = x;
  _sai._g5x_y = y;
  _sai._g5x_z = z;
  _sai._g5x_a = a;  /*AA*/
  _sai._g5x_b = b;  /*BB*/
  _sai._g5x_c = c;  /*CC*/
  stay_at(machine);
}

void SET_G92_OFFSET(double x, double y, double z,
                    double a, double b, double c,
                    double /*u*/, double /*v*/, double /*w*/) {
  ECHO_WITH_ARGS("{:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}",
                      x, y, z, a, b, c);
  Point machine = machine_position();
  _sai._program_position_a = _sai._program_position_a + _sai._g92_a - a;/*AA*/
  _sai._program_position_b = _sai._program_position_b + _sai._g92_b - b;/*BB*/
  _sai._program_position_c = _sai._program_position_c + _sai._g92_c - c;/*CC*/

  _sai._g92_x = x;
  _sai._g92_y = y;
  _sai._g92_z = z;
  _sai._g92_a = a;  /*AA*/
  _sai._g92_b = b;  /*BB*/
  _sai._g92_c = c;  /*CC*/
  stay_at(machine);
}

/* The axes other than X, Y and Z are lengths too unless they are ANGULAR.
   There is no U, V or W position here, only the tool offset. */
static void scale_linear_axes(double factor)
{
  if (!axisKindsAngular(_sai._axis_kinds, AXIS_A)) {
    _sai._program_position_a *= factor;
    _sai._g5x_a *= factor;
    _sai._g92_a *= factor;
    _sai._tool_offset.a *= factor;
  }
  if (!axisKindsAngular(_sai._axis_kinds, AXIS_B)) {
    _sai._program_position_b *= factor;
    _sai._g5x_b *= factor;
    _sai._g92_b *= factor;
    _sai._tool_offset.b *= factor;
  }
  if (!axisKindsAngular(_sai._axis_kinds, AXIS_C)) {
    _sai._program_position_c *= factor;
    _sai._g5x_c *= factor;
    _sai._g92_c *= factor;
    _sai._tool_offset.c *= factor;
  }
  if (!axisKindsAngular(_sai._axis_kinds, AXIS_U))
    _sai._tool_offset.u *= factor;
  if (!axisKindsAngular(_sai._axis_kinds, AXIS_V))
    _sai._tool_offset.v *= factor;
  if (!axisKindsAngular(_sai._axis_kinds, AXIS_W))
    _sai._tool_offset.w *= factor;
}

void USE_LENGTH_UNITS(CANON_UNITS in_unit)
{
  if (in_unit == CANON_UNITS_INCHES)
    {
      PRINT("USE_LENGTH_UNITS(CANON_UNITS_INCHES)\n");
      if (_sai._length_unit_type == CANON_UNITS_MM)
        {
          _sai._length_unit_type = CANON_UNITS_INCHES;
          _sai._length_unit_factor = 25.4;

          _sai._program_position_x /= 25.4;
          _sai._program_position_y /= 25.4;
          _sai._program_position_z /= 25.4;

          _sai._g5x_x /= 25.4;
          _sai._g5x_y /= 25.4;
          _sai._g5x_z /= 25.4;

          _sai._g92_x /= 25.4;
          _sai._g92_y /= 25.4;
          _sai._g92_z /= 25.4;

          _sai._g68_x /= 25.4;
          _sai._g68_y /= 25.4;
          _sai._g68_z /= 25.4;

          _sai._tool_offset.tran.x /= 25.4;
          _sai._tool_offset.tran.y /= 25.4;
          _sai._tool_offset.tran.z /= 25.4;

          scale_linear_axes(1 / 25.4);
        }
    }
  else if (in_unit == CANON_UNITS_MM)
    {
      PRINT("USE_LENGTH_UNITS(CANON_UNITS_MM)\n");
      if (_sai._length_unit_type == CANON_UNITS_INCHES)
        {
          _sai._length_unit_type = CANON_UNITS_MM;
          _sai._length_unit_factor = 1.0;

          _sai._program_position_x *= 25.4;
          _sai._program_position_y *= 25.4;
          _sai._program_position_z *= 25.4;

          _sai._g5x_x *= 25.4;
          _sai._g5x_y *= 25.4;
          _sai._g5x_z *= 25.4;

          _sai._g92_x *= 25.4;
          _sai._g92_y *= 25.4;
          _sai._g92_z *= 25.4;

          _sai._g68_x *= 25.4;
          _sai._g68_y *= 25.4;
          _sai._g68_z *= 25.4;

          _sai._tool_offset.tran.x *= 25.4;
          _sai._tool_offset.tran.y *= 25.4;
          _sai._tool_offset.tran.z *= 25.4;

          scale_linear_axes(25.4);
        }
    }
  else
    PRINT("USE_LENGTH_UNITS(UNKNOWN)\n");
}

/* Free Space Motion */
void SET_TRAVERSE_RATE(double rate)
{
  PRINT("SET_TRAVERSE_RATE({:.4f})\n", rate);
  _sai._traverse_rate = rate;
}

void JOINT_TRAVERSE(int /*line_number*/, const double *joints, int have_joints,
                    double x, double y, double z,
                    double a, double b, double c,
                    double /*u*/, double /*v*/, double /*w*/)
{
  if (have_joints && joints) {
    ECHO_WITH_ARGS("[{:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}], "
                   "{:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}",
                   joints[0], joints[1], joints[2], joints[3], joints[4],
                   joints[5], joints[6], joints[7], joints[8], x, y, z, a, b, c);
  } else {
    ECHO_WITH_ARGS("{:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}", x, y, z, a, b, c);
  }
  _sai._program_position_x = x;
  _sai._program_position_y = y;
  _sai._program_position_z = z;
  _sai._program_position_a = a;
  _sai._program_position_b = b;
  _sai._program_position_c = c;
}

void JOINT_FEED(int /*line_number*/, const double *joints, int have_joints,
                double x, double y, double z,
                double a, double b, double c,
                double /*u*/, double /*v*/, double /*w*/,
                double seconds)
{
  if (have_joints && joints) {
    ECHO_WITH_ARGS("[{:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}], "
                   "{:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}",
                   joints[0], joints[1], joints[2], joints[3], joints[4],
                   joints[5], joints[6], joints[7], joints[8], x, y, z, a, b, c, seconds);
  } else {
    ECHO_WITH_ARGS("{:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}, {:.4f}", x, y, z, a, b, c, seconds);
  }
  _sai._program_position_x = x;
  _sai._program_position_y = y;
  _sai._program_position_z = z;
  _sai._program_position_a = a;
  _sai._program_position_b = b;
  _sai._program_position_c = c;
}

void STRAIGHT_TRAVERSE( int /*line_number*/,
 double x, double y, double z
 , double a /*AA*/
 , double b /*BB*/
 , double c /*CC*/
 , double /*u*/, double /*v*/, double /*w*/
)
{
  ECHO_WITH_ARGS("{:.4f}, {:.4f}, {:.4f}"
         ", {:.4f}" /*AA*/
         ", {:.4f}" /*BB*/
         ", {:.4f}" /*CC*/
         , x, y, z
         , a /*AA*/
         , b /*BB*/
         , c /*CC*/
         );
  _sai._program_position_x = x;
  _sai._program_position_y = y;
  _sai._program_position_z = z;
  _sai._program_position_a = a; /*AA*/
  _sai._program_position_b = b; /*BB*/
  _sai._program_position_c = c; /*CC*/
}

/* Machining Attributes */
void SET_FEED_MODE(int spindle, int mode)
{
  PRINT("SET_FEED_MODE({}, {})\n", spindle, mode);
  _sai._feed_mode = mode;
}
void SET_FEED_RATE(double rate)
{
  PRINT("SET_FEED_RATE({:.4f})\n", rate);
  _sai._feed_rate = rate;
}

void SET_FEED_REFERENCE(CANON_FEED_REFERENCE reference)
{
  PRINT("SET_FEED_REFERENCE({})\n",
         (reference == CANON_WORKPIECE) ? "CANON_WORKPIECE" : "CANON_XYZ");
}

extern void SET_MOTION_CONTROL_MODE(CANON_MOTION_MODE mode, double tolerance,
                                    int planner_type, double scurve_peak_scale,
                                    double angular_tolerance)
{
  /* G64_R_PLANNER: standalone-interp echo of the optional planner mode */
  if (planner_type >= 0 || scurve_peak_scale >= 0.0)
    PRINT("SET_PLANNER_MODE(type={}, peak_scale={:f})\n", planner_type, scurve_peak_scale);
  _sai.motion_tolerance = 0;
  if (mode == CANON_EXACT_STOP)
    {
      PRINT("SET_MOTION_CONTROL_MODE(CANON_EXACT_STOP)\n");
      _sai._motion_mode = CANON_EXACT_STOP;
    }
  else if (mode == CANON_EXACT_PATH)
    {
      PRINT("SET_MOTION_CONTROL_MODE(CANON_EXACT_PATH)\n");
      _sai._motion_mode = CANON_EXACT_PATH;
    }
  else if (mode == CANON_CONTINUOUS)
    {
      _sai.motion_tolerance = tolerance;
      if (angular_tolerance > 0.0)
        PRINT("SET_MOTION_CONTROL_MODE(CANON_CONTINUOUS, {:f}, {:f})\n", tolerance, angular_tolerance);
      else
        PRINT("SET_MOTION_CONTROL_MODE(CANON_CONTINUOUS, {:f})\n", tolerance);
      _sai._motion_mode = CANON_CONTINUOUS;
    }
  else
    PRINT("SET_MOTION_CONTROL_MODE(UNKNOWN)\n");
}

extern void SET_NAIVECAM_TOLERANCE(double tolerance)
{
  _sai.naivecam_tolerance = tolerance;
  PRINT("SET_NAIVECAM_TOLERANCE({:.4f})\n", tolerance);
}

void SELECT_PLANE(CANON_PLANE in_plane)
{
  PRINT("SELECT_PLANE(CANON_PLANE_{})\n",
         ((in_plane == CANON_PLANE::XY) ? "XY" :
          (in_plane == CANON_PLANE::YZ) ? "YZ" :
          (in_plane == CANON_PLANE::XZ) ? "XZ" : "UNKNOWN"));
  _sai._active_plane = in_plane;
}

void SET_CUTTER_RADIUS_COMPENSATION(double radius)
{PRINT("SET_CUTTER_RADIUS_COMPENSATION({:.4f})\n", radius);}

void START_CUTTER_RADIUS_COMPENSATION(int side)
{PRINT("START_CUTTER_RADIUS_COMPENSATION({})\n",
        (side == CANON_SIDE_LEFT)  ? "LEFT"  :
        (side == CANON_SIDE_RIGHT) ? "RIGHT" : "UNKNOWN");
}

void STOP_CUTTER_RADIUS_COMPENSATION()
{PRINT ("STOP_CUTTER_RADIUS_COMPENSATION()\n");}

void START_SPEED_FEED_SYNCH()
{PRINT ("START_SPEED_FEED_SYNCH()\n");}

void STOP_SPEED_FEED_SYNCH()
{PRINT ("STOP_SPEED_FEED_SYNCH()\n");}

/* Machining Functions */

/* Machining Functions G_5_2 */
void NURBS_G5_FEED(int /*lineno*/, const std::vector<NURBS_CONTROL_POINT>& nurbs_control_points, unsigned int /*nurbs_order*/, CANON_PLANE /*plane*/) {
  ECHO_WITH_ARGS("{}, ...", nurbs_control_points.size());

  _sai._program_position_x = nurbs_control_points[nurbs_control_points.size()-1].NURBS_X;
  _sai._program_position_y = nurbs_control_points[nurbs_control_points.size()-1].NURBS_Y;
}

/* Machining Functions G_6_2 */
void NURBS_G6_FEED(int /*lineno*/, const std::vector<NURBS_G6_CONTROL_POINT>& nurbs_control_points, unsigned int /*k*/, double /*feedrate*/, int /*l*/, CANON_PLANE /*plane*/) {
  //fprintf(_outfile, "%5d ", _line_number++);
  print_nc_line_number();
  fmt::print(_outfile, "saicanon NURBS_G6_FEED_({}, ...)\n", nurbs_control_points.size());

  _sai._program_position_x = nurbs_control_points[nurbs_control_points.size()-1].NURBS_X;
  _sai._program_position_y = nurbs_control_points[nurbs_control_points.size()-1].NURBS_Y;
}

void ARC_FEED(int /*line_number*/,
 double first_end, double second_end,
 double first_axis, double second_axis, int rotation, double axis_end_point
 , double a /*AA*/
 , double b /*BB*/
 , double c /*CC*/
 , double /*u*/, double /*v*/, double /*w*/
)
{
  ECHO_WITH_ARGS("{:.4f}, {:.4f}, {:.4f}, {:.4f}, {}, {:.4f}"
         ", {:.4f}" /*AA*/
         ", {:.4f}" /*BB*/
         ", {:.4f}" /*CC*/
         , first_end, second_end, first_axis, second_axis,
         rotation, axis_end_point
         , a /*AA*/
         , b /*BB*/
         , c /*CC*/
         );
  if (_sai._active_plane == CANON_PLANE::XY)
    {
      _sai._program_position_x = first_end;
      _sai._program_position_y = second_end;
      _sai._program_position_z = axis_end_point;
    }
  else if (_sai._active_plane == CANON_PLANE::YZ)
    {
      _sai._program_position_x = axis_end_point;
      _sai._program_position_y = first_end;
      _sai._program_position_z = second_end;
    }
  else /* if (_active_plane == CANON_PLANE::XZ) */
    {
      _sai._program_position_x = second_end;
      _sai._program_position_y = axis_end_point;
      _sai._program_position_z = first_end;
    }
  _sai._program_position_a = a; /*AA*/
  _sai._program_position_b = b; /*BB*/
  _sai._program_position_c = c; /*CC*/
}

void STRAIGHT_FEED(int /*line_number*/,
 double x, double y, double z
 , double a /*AA*/
 , double b /*BB*/
 , double c /*CC*/
 , double /*u*/, double /*v*/, double /*w*/
)
{
  ECHO_WITH_ARGS("{:.4f}, {:.4f}, {:.4f}"
         ", {:.4f}" /*AA*/
         ", {:.4f}" /*BB*/
         ", {:.4f}" /*CC*/
         , x, y, z
         , a /*AA*/
         , b /*BB*/
         , c /*CC*/
         );
  _sai._program_position_x = x;
  _sai._program_position_y = y;
  _sai._program_position_z = z;
  _sai._program_position_a = a; /*AA*/
  _sai._program_position_b = b; /*BB*/
  _sai._program_position_c = c; /*CC*/
}


/* This models backing the probe off 0.01 inch or 0.254 mm from the probe
point towards the previous location after the probing, if the probe
point is not the same as the previous point -- which it should not be. */

void STRAIGHT_PROBE(int /*line_number*/,
 double x, double y, double z
 , double a /*AA*/
 , double b /*BB*/
 , double c /*CC*/
 , double /*u*/, double /*v*/, double /*w*/, unsigned char /*probe_type*/
)
{
  double distance;
  double dx, dy, dz;
  double backoff;

  dx = (_sai._program_position_x - x);
  dy = (_sai._program_position_y - y);
  dz = (_sai._program_position_z - z);
  distance = sqrt((dx * dx) + (dy * dy) + (dz * dz));

  ECHO_WITH_ARGS("{:.4f}, {:.4f}, {:.4f}"
         ", {:.4f}" /*AA*/
         ", {:.4f}" /*BB*/
         ", {:.4f}" /*CC*/
         , x, y, z
         , a /*AA*/
         , b /*BB*/
         , c /*CC*/
         );
  _sai._probe_position_x = x;
  _sai._probe_position_y = y;
  _sai._probe_position_z = z;
  _sai._probe_position_a = a; /*AA*/
  _sai._probe_position_b = b; /*BB*/
  _sai._probe_position_c = c; /*CC*/
  if (distance != 0)
    {
      backoff = ((_sai._length_unit_type == CANON_UNITS_MM) ? 0.254 : 0.01);
      _sai._program_position_x = (x + (backoff * (dx / distance)));
      _sai._program_position_y = (y + (backoff * (dy / distance)));
      _sai._program_position_z = (z + (backoff * (dz / distance)));
    }
  _sai._program_position_a = a; /*AA*/
  _sai._program_position_b = b; /*BB*/
  _sai._program_position_c = c; /*CC*/
}


void RIGID_TAP(int /*line_number*/, double x, double y, double z, double /*scale*/)
{
    ECHO_WITH_ARGS("{:.4f}, {:.4f}, {:.4f}", x, y, z);
}


void DWELL(double seconds)
{
  ECHO_WITH_ARGS("{:.4f}", seconds);
}

/* Spindle Functions */
void SPINDLE_RETRACT_TRAVERSE()
{PRINT("SPINDLE_RETRACT_TRAVERSE()\n");}

void SET_SPINDLE_MODE(int spindle, double arg) {
  PRINT("SET_SPINDLE_MODE({} {:.4f})\n", spindle, arg);
}

void START_SPINDLE_CLOCKWISE(int spindle, int /*wait_for_atspeed*/)
{
  PRINT("START_SPINDLE_CLOCKWISE({})\n", spindle);
  _sai._spindle_turning[spindle] = ((_sai._spindle_speed[spindle] == 0) ? CANON_STOPPED :
                                                   CANON_CLOCKWISE);
}

void START_SPINDLE_COUNTERCLOCKWISE(int spindle, int /*wait_for_atspeed*/)
{
  PRINT("START_SPINDLE_COUNTERCLOCKWISE({})\n", spindle);
  _sai._spindle_turning[spindle] = ((_sai._spindle_speed[spindle] == 0) ? CANON_STOPPED :
                                                   CANON_COUNTERCLOCKWISE);
}

void SET_SPINDLE_SPEED(int spindle, double rpm)
{
  PRINT("SET_SPINDLE_SPEED({}, {:.4f})\n", spindle, rpm);
  _sai._spindle_speed[spindle] = rpm;
}

void STOP_SPINDLE_TURNING(int spindle, int /*wait_for_atspeed*/)
{
  PRINT("STOP_SPINDLE_TURNING({})\n", spindle);
  _sai._spindle_turning[spindle] = CANON_STOPPED;
}

void SPINDLE_RETRACT()
{PRINT("SPINDLE_RETRACT()\n");}

void ORIENT_SPINDLE(int spindle, double orientation, int mode)
{PRINT("ORIENT_SPINDLE({}, {:.4f}, {})\n", spindle, orientation, mode);
}

void WAIT_SPINDLE_ORIENT_COMPLETE(int spindle, double timeout)
{
  PRINT("SPINDLE.{}.WAIT_ORIENT_COMPLETE({:.4f})\n", spindle, timeout);
}

void USE_NO_SPINDLE_FORCE()
{PRINT("USE_NO_SPINDLE_FORCE()\n");}

/* Tool Functions */
void SET_TOOL_TABLE_ENTRY(int toolno, const EmcPose& offset, double diameter,
                          double frontangle, double backangle, int orientation) {
    auto it = _sai._tools.find(toolno);
    if (it == _sai._tools.end()) {
        UNEXPECTED_MSG;
        return;
    }

    CANON_TOOL_TABLE &tdata = it->second;
    tdata.offset = offset;
    tdata.diameter = diameter;
    tdata.frontangle = frontangle;
    tdata.backangle = backangle;
    tdata.orientation = orientation;

    ECHO_WITH_ARGS("{}, {:.4f} {:.4f} {:.4f} {:.4f} {:.4f} {:.4f} {:.4f} {:.4f} {:.4f}, {:.4f}, {:.4f}, {}",
            toolno,
            offset.tran.x, offset.tran.y, offset.tran.z, offset.a, offset.b, offset.c, offset.u, offset.v, offset.w,
            frontangle, backangle, orientation);
}

void USE_TOOL_LENGTH_OFFSET(const EmcPose& offset)
{
    Point machine = machine_position();
    _sai._program_position_a += _sai._tool_offset.a - offset.a;
    _sai._program_position_b += _sai._tool_offset.b - offset.b;
    _sai._program_position_c += _sai._tool_offset.c - offset.c;
    _sai._tool_offset = offset;
    stay_at(machine);
    ECHO_WITH_ARGS("{:.4f} {:.4f} {:.4f}, {:.4f} {:.4f} {:.4f}, {:.4f} {:.4f} {:.4f}",
         offset.tran.x, offset.tran.y, offset.tran.z, offset.a, offset.b, offset.c, offset.u, offset.v, offset.w);
}

void USE_TOOL_LENGTH_OFFSET(const EmcPose& offset, const EmcPose& /*point*/)
{
    USE_TOOL_LENGTH_OFFSET(offset);
}

void CHANGE_TOOL()
{
  PRINT("CHANGE_TOOL()\n");
  _sai._tool_in_spindle = _sai._selected_tool;
}

void SELECT_TOOL(int tool)
{
  PRINT("SELECT_TOOL({})\n", tool);
  _sai._selected_tool = tool;
}

void CHANGE_TOOL_NUMBER(int toolno)
{
  PRINT("CHANGE_TOOL_NUMBER({})\n", toolno);
  _sai._tool_in_spindle = toolno;
}

void RELOAD_TOOLDATA(void)
{
  PRINT("RELOAD_TOOLDATA()\n");
}


/* Misc Functions */

void CLAMP_AXIS(CANON_AXIS axis)
{PRINT("CLAMP_AXIS({})\n",
        (axis == CANON_AXIS_X) ? "CANON_AXIS_X" :
        (axis == CANON_AXIS_Y) ? "CANON_AXIS_Y" :
        (axis == CANON_AXIS_Z) ? "CANON_AXIS_Z" :
        (axis == CANON_AXIS_A) ? "CANON_AXIS_A" :
        (axis == CANON_AXIS_B) ? "CANON_AXIS_B" :
        (axis == CANON_AXIS_C) ? "CANON_AXIS_C" : "UNKNOWN");}

void COMMENT(std::string_view s)
{PRINT("COMMENT(\"{}\")\n", s);}

void DISABLE_ADAPTIVE_FEED()
{PRINT("DISABLE_ADAPTIVE_FEED()\n");}

void DISABLE_FEED_HOLD()
{PRINT("DISABLE_FEED_HOLD()\n");}

void DISABLE_FEED_OVERRIDE()
{PRINT("DISABLE_FEED_OVERRIDE()\n"); fo_enable = false; }

void DISABLE_SPEED_OVERRIDE(int spindle)
{PRINT("DISABLE_SPEED_OVERRIDE({})\n", spindle); so_enable = false; }

void ENABLE_ADAPTIVE_FEED()
{PRINT("ENABLE_ADAPTIVE_FEED()\n");}

void ENABLE_FEED_HOLD()
{PRINT("ENABLE_FEED_HOLD()\n");}

void ENABLE_FEED_OVERRIDE()
{PRINT("ENABLE_FEED_OVERRIDE()\n"); fo_enable = true; }

void ENABLE_SPEED_OVERRIDE(int spindle)
{PRINT("ENABLE_SPEED_OVERRIDE({})\n", spindle); so_enable = true; }

void LOCK_SPEED_OVERRIDE(int spindle)
{PRINT("LOCK_SPEED_OVERRIDE({})\n", spindle); }

void FLOOD_OFF()
{
  PRINT("FLOOD_OFF()\n");
  _sai._flood = 0;
}

void FLOOD_ON()
{
  PRINT("FLOOD_ON()\n");
  _sai._flood = 1;
}

void EXIT_CANON()
{
}

void INIT_CANON()
{
}

void MESSAGE(std::string_view s)
{PRINT("MESSAGE(\"{}\")\n", s);}

void LOG(std::string_view s)
{PRINT("LOG(\"{}\")\n", s);}
void LOGOPEN(std::string_view s)
{PRINT("LOGOPEN(\"{}\")\n", s);}
void LOGAPPEND(std::string_view s)
{PRINT("LOGAPPEND(\"{}\")\n", s);}
void LOGCLOSE()
{PRINT("LOGCLOSE()\n");}

void MIST_OFF()
{
  PRINT("MIST_OFF()\n");
  _sai._mist = 0;
}

void MIST_ON()
{
  PRINT("MIST_ON()\n");
  _sai._mist = 1;
}

void PALLET_SHUTTLE()
{PRINT("PALLET_SHUTTLE()\n");}

void TURN_PROBE_OFF()
{PRINT("TURN_PROBE_OFF()\n");}

void TURN_PROBE_ON()
{PRINT("TURN_PROBE_ON()\n");}

void UNCLAMP_AXIS(CANON_AXIS axis)
{PRINT("UNCLAMP_AXIS({})\n",
        (axis == CANON_AXIS_X) ? "CANON_AXIS_X" :
        (axis == CANON_AXIS_Y) ? "CANON_AXIS_Y" :
        (axis == CANON_AXIS_Z) ? "CANON_AXIS_Z" :
        (axis == CANON_AXIS_A) ? "CANON_AXIS_A" :
        (axis == CANON_AXIS_B) ? "CANON_AXIS_B" :
        (axis == CANON_AXIS_C) ? "CANON_AXIS_C" : "UNKNOWN");}

/* Program Functions */

void PROGRAM_STOP()
{PRINT("PROGRAM_STOP()\n");}

void SET_BLOCK_DELETE(bool state)
{_sai.block_delete = state;} //state == ON, means we don't interpret lines starting with "/"

bool GET_BLOCK_DELETE()
{return _sai.block_delete;} //state == ON, means we  don't interpret lines starting with "/"

void SET_OPTIONAL_PROGRAM_STOP(bool state)
{_sai.optional_program_stop = state;} //state == ON, means we stop

bool GET_OPTIONAL_PROGRAM_STOP()
{return _sai.optional_program_stop;} //state == ON, means we stop

void OPTIONAL_PROGRAM_STOP()
{PRINT("OPTIONAL_PROGRAM_STOP()\n");}

void PROGRAM_END()
{PRINT("PROGRAM_END()\n");}


/*************************************************************************/

/* Canonical "Give me information" functions

In general, returned values are valid only if any canonical do it commands
that may have been called for have been executed to completion. If a function
returns a valid value regardless of execution, that is noted in the comments
below.

*/

/* The interpreter is not using this function
// Returns the system angular unit factor, in units / degree
extern double GET_EXTERNAL_ANGLE_UNIT_FACTOR()
{
  return 1;
}
*/

/* MGS - FIXME - These functions should not be stubbed out to return constants.
They should return variable values... */
int GET_EXTERNAL_ADAPTIVE_FEED_ENABLE() {return 0;}
int GET_EXTERNAL_FEED_OVERRIDE_ENABLE() {return fo_enable;}
double GET_EXTERNAL_MOTION_CONTROL_TOLERANCE() { return _sai.motion_tolerance;}
double GET_EXTERNAL_MOTION_CONTROL_NAIVECAM_TOLERANCE()
                                        { return _sai.naivecam_tolerance; }
double GET_EXTERNAL_LENGTH_UNITS() {return _sai._external_length_units;}
int GET_EXTERNAL_FEED_HOLD_ENABLE() {return 1;}
int GET_EXTERNAL_AXIS_MASK() {return _sai._axis_mask;}
double GET_EXTERNAL_ANGLE_UNITS() {return 1.0;}
int GET_EXTERNAL_SELECTED_TOOL() { return _sai._selected_tool; }
int GET_EXTERNAL_SPINDLE_OVERRIDE_ENABLE(int /*spindle*/) {return so_enable;}
void START_SPEED_FEED_SYNCH(int /*spindle*/, double sync, bool vel, double angle_degrees)
{
    // only print the angle when one was asked for, so that the expected output
    // of tests predating the D word stays valid
    if (angle_degrees != 0.0)
        PRINT("START_SPEED_FEED_SYNC({:f},{:d},{:f})\n", sync, vel, angle_degrees);
    else
        PRINT("START_SPEED_FEED_SYNC({:f},{:d})\n", sync, vel);
}
CANON_MOTION_MODE motion_mode;

int GET_EXTERNAL_DIGITAL_INPUT(int /*index*/, int def) { return def; }
double GET_EXTERNAL_ANALOG_INPUT(int /*index*/, double def) { return def; }
int WAIT(int /*index*/, int /*input_type*/, int /*wait_type*/, double /*timeout*/) { return 0; }
int UNLOCK_ROTARY(int /*line_no*/, int /*joint_num*/) {return 0;}
int LOCK_ROTARY(int /*line_no*/, int /*joint_num*/) {return 0;}

/* Returns the system feed rate */
double GET_EXTERNAL_FEED_RATE()
{
  return _sai._feed_rate;
}

/* Returns the system flood coolant setting zero = off, non-zero = on */
int GET_EXTERNAL_FLOOD()
{
  return _sai._flood;
}

/* Returns the system length unit type */
CANON_UNITS GET_EXTERNAL_LENGTH_UNIT_TYPE()
{
  return _sai._length_unit_type;
}

/* Returns the system mist coolant setting zero = off, non-zero = on */
extern int GET_EXTERNAL_MIST()
{
  return _sai._mist;
}

// Returns the current motion control mode
extern CANON_MOTION_MODE GET_EXTERNAL_MOTION_CONTROL_MODE()
{
  return _sai._motion_mode;
}

extern int GET_EXTERNAL_KINS_TYPE()
{
  return 0;
}

extern int GET_EXTERNAL_KINS_TYPE_FLAGS(int ktype)
{
  (void)ktype;
  return -1;
}

extern int GET_EXTERNAL_G68_FRAME(double * /*origin*/, double * /*rotation*/)
{
  return -1;
}

extern bool GET_EXTERNAL_KINEMATICS_IDENTITY()
{
  return true;
}

extern int GET_EXTERNAL_HAL_VALUE(const char * /*name*/, double * /*value*/)
{
  return -EFAULT;
}

extern void *GET_EXTERNAL_KINEMATICS(const struct KinematicsUserOps **ops, const char **why)
{
  if (ops) { *ops = NULL; }
  if (why) { *why = "the standalone interpreter has no machine"; }
  return NULL;
}

void SET_PARAMETER_FILE_NAME(std::string_view name)
{
  _parameter_file_name = name;
}

std::string GET_EXTERNAL_PARAMETER_FILE_NAME()
{
  return _parameter_file_name;
}

CANON_PLANE GET_EXTERNAL_PLANE()
{
  return _sai._active_plane;
}

/* returns the current position. XXX fix sai for uvw */
CANON_POSITION GET_EXTERNAL_POSITION()
{
  CANON_POSITION pos; // u, v, w stay 0
  pos.x = _sai._program_position_x;
  pos.y = _sai._program_position_y;
  pos.z = _sai._program_position_z;
  pos.a = _sai._program_position_a;
  pos.b = _sai._program_position_b;
  pos.c = _sai._program_position_c;
  return pos;
}

int GET_EXTERNAL_JOINT_POSITIONS(double * /*joints*/, int /*max*/)
{
    return 0;
}

/* returns the position at the last probe trip. This is only valid
   once the probe command has executed to completion. */
CANON_POSITION GET_EXTERNAL_PROBE_POSITION()
{
  CANON_POSITION pos; // u, v, w stay 0
  pos.x = _sai._probe_position_x;
  pos.y = _sai._probe_position_y;
  pos.z = _sai._probe_position_z;
  pos.a = _sai._probe_position_a;
  pos.b = _sai._probe_position_b;
  pos.c = _sai._probe_position_c;
  return pos;
}

/* Returns the value for any analog non-contact probing. */
/* This is a dummy of a dummy, returning a useless value. */
/* It is not expected this will ever be called. */
extern double GET_EXTERNAL_PROBE_VALUE()
{
  return 1.0;
}

extern int GET_EXTERNAL_PROBE_TRIPPED_VALUE()
{
    return 0;
}

/* Returns zero if queue is not empty, non-zero if the queue is empty */
/* In the stand-alone interpreter, there is no queue, so it is always empty */
extern int GET_EXTERNAL_QUEUE_EMPTY()
{
  return 1;
}

/* Returns the system value for spindle speed in rpm */
double GET_EXTERNAL_SPEED(int spindle)
{
  return _sai._spindle_speed[spindle];
}

/* Returns the system value for direction of spindle turning */
extern CANON_DIRECTION GET_EXTERNAL_SPINDLE(int spindle)
{
  return _sai._spindle_turning[spindle];
}

extern int GET_EXTERNAL_TOOL_IN_SPINDLE()
{
  return _sai._tool_in_spindle;
}

extern CANON_TOOL_TABLE GET_EXTERNAL_TOOL(int toolno)
{
  CANON_TOOL_TABLE tdata = CANON_TOOL_TABLE_INIT; // toolno -1: no such tool
  if (toolno == 0) {
      // no tool, as on a machine with a non-random tool changer
      tdata.toolno = 0;
      tdata.pocketno = 0;
      return tdata;
  }
  auto it = _sai._tools.find(toolno);
  if (it != _sai._tools.end()) {
      tdata = it->second;
  }
  return tdata;
}

/* The standalone interpreter has no machine, so no axis limits */
double GET_EXTERNAL_AXIS_MAX_VELOCITY(int /*axis*/)
{
  return 0.0;
}

double GET_EXTERNAL_SPINDLE_MAX_VELOCITY(int /*spindle*/)
{
  return 0.0;
}

/* Returns the system traverse rate */
double GET_EXTERNAL_TRAVERSE_RATE()
{
  return _sai._traverse_rate;
}

USER_DEFINED_FUNCTION_TYPE USER_DEFINED_FUNCTION[USER_DEFINED_FUNCTION_NUM] = {NULL};

int USER_DEFINED_FUNCTION_ADD(USER_DEFINED_FUNCTION_TYPE func, int num)
{
  if (num < 0 || num >= USER_DEFINED_FUNCTION_NUM) {
    return -1;
  }

  USER_DEFINED_FUNCTION[num] = func;

  return 0;
}

void SET_MOTION_OUTPUT_BIT(int index)
{
    PRINT("SET_MOTION_OUTPUT_BIT({})\n", index);
    return;
}

void CLEAR_MOTION_OUTPUT_BIT(int index)
{
    PRINT("CLEAR_MOTION_OUTPUT_BIT({})\n", index);
    return;
}

void SET_MOTION_OUTPUT_VALUE(int index, double value)
{
    PRINT("SET_MOTION_OUTPUT_VALUE({},{:f})\n", index, value);
    return;
}

void SET_AUX_OUTPUT_BIT(int index)
{
    PRINT("SET_AUX_OUTPUT_BIT({})\n", index);
    return;
}

void CLEAR_AUX_OUTPUT_BIT(int index)
{
    PRINT("CLEAR_AUX_OUTPUT_BIT({})\n", index);
    return;
}

void SET_AUX_OUTPUT_VALUE(int index, double value)
{
    PRINT("SET_AUX_OUTPUT_VALUE({},{:f})\n", index, value);
    return;
}

EmcPose GET_EXTERNAL_TOOL_LENGTH_OFFSET()
{
    return _sai._tool_offset;
}

void FINISH(void) {
    PRINT("FINISH()\n");
}

void ON_RESET(void)
{
    PRINT("ON_RESET()\n");
}

int GET_EXTERNAL_TC_FAULT()
{
    return _sai._toolchanger_fault;
}

int GET_EXTERNAL_TC_REASON()
{
    return _sai._toolchanger_reason;
}

int GET_EXTERNAL_OFFSET_APPLIED() {
    return 0;
};

EmcPose GET_EXTERNAL_OFFSETS() {
    EmcPose e;
    e.tran.x = 0;
    e.tran.y = 0;
    e.tran.z = 0;
    e.a      = 0;
    e.b      = 0;
    e.c      = 0;
    e.u      = 0;
    e.v      = 0;
    e.w      = 0;
    return e;
};

/* Sends error message */
void CANON_ERROR(std::string_view message)
{
    PRINT("CANON_ERROR({})\n", message);
}

void reset_internals()
{
  _sai = StandaloneInterpInternals();
}

StandaloneInterpInternals::StandaloneInterpInternals() :
  _active_plane(CANON_PLANE::XY),
  _tool_in_spindle(0),
  _selected_tool(0),
  _feed_mode(0),
  _feed_rate(0.0),
  _flood(0),
  _external_length_units(1.0),
  _axis_mask(0x3f), /* XYZABC unless the INI names the axes */
  _axis_kinds(axisKindsDefault()),
  _length_unit_factor(1), /* 1 for MM 25.4 for inch */
  _length_unit_type(CANON_UNITS_MM),
  _line_number(1),
  _mist(0),
  _motion_mode(CANON_CONTINUOUS),
  _probe_position_a(0), /*AA*/
  _probe_position_b(0), /*BB*/
  _probe_position_c(0), /*CC*/
  _probe_position_x(0),
  _probe_position_y(0),
  _probe_position_z(0),
  _g5x_x(0),
  _g5x_y(0.0),
  _g5x_z(0.0),
  _g5x_a(0.0),
  _g5x_b(0.0),
  _g5x_c(0.0),
  _g92_x(0.0),
  _g92_y(0.0),
  _g92_z(0.0),
  _g92_a(0.0),
  _g92_b(0.0),
  _g92_c(0.0),
  _xy_rotation(0.0),
  _g68_x(0.0),
  _g68_y(0.0),
  _g68_z(0.0),
  _g68_rotation{1, 0, 0, 0, 1, 0, 0, 0, 1},
  _program_position_a(0), /*AA*/
  _program_position_b(0), /*BB*/
  _program_position_c(0), /*CC*/
  _program_position_x(0),
  _program_position_y(0),
  _program_position_z(0),
  _spindle_speed{0},
  _spindle_turning{CANON_STOPPED},
  _tools{},
  /* optional program stop */
  optional_program_stop(ON), //set enabled by default (previous EMC behaviour)
  /* optional block delete */
  block_delete(ON), //set enabled by default (previous EMC behaviour)
  motion_tolerance(0.),
  naivecam_tolerance(0.),
  /* Dummy status variables */
  _traverse_rate(0.0),

  _tool_offset({}),
  _toolchanger_fault(false),
  _toolchanger_reason(0)
{
}
void UPDATE_TAG(const StateTag& /*tag*/){
    //Do nothing
}

void SELECT_KINS_TYPE(int switchkins_type)
{
    ECHO_WITH_ARGS("{}", switchkins_type);
}
