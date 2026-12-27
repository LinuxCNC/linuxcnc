#ifndef SAICANON_HH
#define SAICANON_HH

#include <stdio.h>
#include <map>
#include <string>
#include <axis_kinds.hh>
#include <rs274ngc/interp_fwd.hh>
#include <nml_intf/canon.hh>

struct StandaloneInterpInternals;
class InterpBase;

extern StandaloneInterpInternals _sai;
extern InterpBase *pinterp;
extern FILE *_outfile;
extern std::string _parameter_file_name;

struct StandaloneInterpInternals
{
  StandaloneInterpInternals();
  /* Dummy world model */

  CANON_PLANE _active_plane;
  int _tool_in_spindle;
  int _selected_tool;
  int _feed_mode;
  double _feed_rate;
  int _flood;
  double _external_length_units;
  int _axis_mask;
  AxisKinds _axis_kinds;
  double _length_unit_factor;
  CANON_UNITS _length_unit_type;
  int _line_number;
  int _mist;
  CANON_MOTION_MODE _motion_mode;
  double _probe_position_a;
  double _probe_position_b;
  double _probe_position_c;
  double _probe_position_x;
  double _probe_position_y;
  double _probe_position_z;
  double _g5x_x;
  double _g5x_y;
  double _g5x_z;
  double _g5x_a;
  double _g5x_b;
  double _g5x_c;
  double _g92_x;
  double _g92_y;
  double _g92_z;
  double _g92_a;
  double _g92_b;
  double _g92_c;
  double _xy_rotation;
  double _g68_x;
  double _g68_y;
  double _g68_z;
  double _g68_rotation[9]; /* identity without a tilted work plane */
  double _program_position_a;
  double _program_position_b;
  double _program_position_c;
  double _program_position_x;
  double _program_position_y;
  double _program_position_z;
  double _spindle_speed[EMCMOT_MAX_SPINDLES];
  CANON_DIRECTION _spindle_turning[EMCMOT_MAX_SPINDLES];
  // The tool table, by tool number. There is no machine to share it with.
  std::map<int, CANON_TOOL_TABLE> _tools;
  /* optional program stop */
  bool optional_program_stop;
  /* optional block delete */
  bool block_delete;
  double motion_tolerance;
  double naivecam_tolerance;
  /* Dummy status variables */
  double _traverse_rate;

  EmcPose _tool_offset;
  bool _toolchanger_fault;
  int  _toolchanger_reason ;
};

void reset_internals();
#endif // SAICANON_HH
