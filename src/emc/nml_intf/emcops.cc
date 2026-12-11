/********************************************************************
* Description: emcops.cc
*   Initialization and other ad hoc functions for NML. This complements
*   the auto-generated emc.cc, which contains all the rote update
*   methods for the message classes.
*
*   Derived from a work by Fred Proctor & Will Shackleford
*
* Author:
* License: GPL Version 2
* System: Linux
*    
* Copyright (c) 2004 All rights reserved.
*
* Last change:
********************************************************************/

#include <nml_intf/emc.hh>
#include <nml_intf/emc_nml.hh>

// EMC_STAT is written to the emcStatus NML buffer every cycle.  If it outgrows
// that buffer, NML::write() rejects the message and status silently stops
// updating -- LinuxCNC then looks hung to every GUI, with nothing failing at
// build time.  The shipped buffers are 20480 bytes (configs/common/*.nml), less
// CMS header overhead, so trip the build well before that.
static_assert(sizeof(EMC_STAT) < 20000,
              "EMC_STAT outgrew the emcStatus NML buffer; "
              "see the B emcStatus lines in configs/common/*.nml");

EMC_AXIS_STAT::EMC_AXIS_STAT()
  : EMC_AXIS_STAT_MSG(EMC_AXIS_STAT_TYPE, sizeof(EMC_AXIS_STAT)),
    minPositionLimit(0.0),
    maxPositionLimit(0.0),
    velocity(0.0)
{
}

EMC_JOINT_STAT::EMC_JOINT_STAT()
  : EMC_JOINT_STAT_MSG(EMC_JOINT_STAT_TYPE, sizeof(EMC_JOINT_STAT)),
    jointType(EMC_LINEAR),
    units(1.0),
    backlash(0.0),
    minPositionLimit(-1.0),
    maxPositionLimit(1.0),
    maxFerror(1.0),
    minFerror(1.0),
    ferrorCurrent(0.0),
    ferrorHighMark(0.0),
    output(0.0),
    input(0.0),
    velocity(0.0),
    inpos(1),
    homing(0),
    homed(0),
    fault(0),
    enabled(0),
    minSoftLimit(0),
    maxSoftLimit(0),
    minHardLimit(0),
    maxHardLimit(0),
    overrideLimits(0)
{
}

EMC_TRAJ_STAT::EMC_TRAJ_STAT()
  : EMC_TRAJ_STAT_MSG(EMC_TRAJ_STAT_TYPE, sizeof(EMC_TRAJ_STAT)),
    linearUnits(1.0),
    angularUnits(1.0),
    cycleTime(0.0),
    joints(1),
    spindles(1),
    axis_mask(1),
    mode(EMC_TRAJ_MODE::FREE),
    enabled(OFF),
    inpos(ON),
    queue(0),
    activeQueue(0),
    queueFull(OFF),
    id(0),
    paused(OFF),
    single_stepping(false),
    scale(0.0),
    rapid_scale(0.0),

    position{},
    actualPosition{},
    part_position{},
    tool_frame{1, 0, 0, 0, 1, 0, 0, 0, 1},
    tool_frame_ok(false),
    jog_frame(0),

    velocity(1.0),
    acceleration(1.0),
    maxVelocity(1.0),
    maxAcceleration(1.0),

    probedPosition{},
    probe_tripped(OFF),
    probing(OFF),
    probeval(0),

    kinematics_type(0),
    motion_type(0),
    distance_to_go(0.0),
    dtg{},
    current_vel(0.0),
    feed_override_enabled(OFF),
    adaptive_feed_enabled(OFF),
    feed_hold_enabled(OFF),
    switchkins_type(0),
    switchkins_seq(0),
    switchkins_changed(false),
    tag()
{
    // -1 = nothing known yet; a zero here would read as "types exist
    // but declare nothing" before motion's first status lands
    for (int i = 0; i < SWITCHKINS_MAX_TYPES; i++) switchkins_flags[i] = -1;
}

EMC_MOTION_STAT::EMC_MOTION_STAT()
  : EMC_MOTION_STAT_MSG(EMC_MOTION_STAT_TYPE, sizeof(EMC_MOTION_STAT)),
    synch_di{},
    synch_do{},
    analog_input{},
    analog_output{},
    misc_error{},
    debug(0),
    on_soft_limit(0),
    external_offsets_applied(0),
    eoffset_pose{},
    numExtraJoints(0),
    jogging_active(0),
    homing_active(false),
    homing_runs(0),
    heartbeat(0)
{
}

EMC_TASK_STAT::EMC_TASK_STAT()
  : EMC_TASK_STAT_MSG(EMC_TASK_STAT_TYPE, sizeof(EMC_TASK_STAT)),
    mode(EMC_TASK_MODE::MANUAL),
    state(EMC_TASK_STATE::ESTOP),
    execState(EMC_TASK_EXEC::DONE),
    interpState(EMC_TASK_INTERP::IDLE),
    callLevel(0),
    callStack{},
    motionLine(0),
    currentLine(0),
    readLine(0),
    optional_stop_state(OFF),
    block_delete_state(OFF),
    input_timeout(OFF),
    file{},
    command{},
    ini_filename{},
    g5x_offset{},
    g5x_index(0),
    g92_offset{},
    rotation_xy(0.0),
    rotation_yz(0.0),
    rotation_zx(0.0),
    g68_offset{},
    g68_rotation{1, 0, 0, 0, 1, 0, 0, 0, 1},
    g68_active(0),
    g68_kins_offset{},
    g68_kins_rotation{1, 0, 0, 0, 1, 0, 0, 0, 1},
    toolOffset{},
    activeSettings{},
    programUnits(CANON_UNITS_MM),
    interpreter_errcode(0),
    task_paused(0),
    delayLeft(0.0),
    queuedMDIcommands(0),
    failedSerial(-1)
{
    int t;

    for (t = 0; t < ACTIVE_G_CODES; t++)
	activeGCodes[t] = -1;
    for (t = 0; t < ACTIVE_M_CODES; t++)
	activeMCodes[t] = -1;
}

EMC_TOOL_STAT::EMC_TOOL_STAT()
  : EMC_TOOL_STAT_MSG(EMC_TOOL_STAT_TYPE, sizeof(EMC_TOOL_STAT)),
    pocketPrepped(-1),
    toolPrepped(-1),
    toolTableSerial(0),
    toolInSpindle(0), // toolno
    toolFromPocket(0), // tool_from_pocket
    toolTableCurrent CANON_TOOL_TABLE_INIT
{
#ifdef TOOL_NML //{
    const struct CANON_TOOL_TABLE tdata = CANON_TOOL_TABLE_INIT;
    int idx;
    for (idx = 0; idx < CANON_POCKETS_MAX; idx++) {
        toolTable[idx] = tdata;
    }
#endif //}
}

EMC_AUX_STAT::EMC_AUX_STAT()
  : EMC_AUX_STAT_MSG(EMC_AUX_STAT_TYPE, sizeof(EMC_AUX_STAT)),
    estop(1)
{
}

EMC_SPINDLE_STAT::EMC_SPINDLE_STAT()
  : EMC_SPINDLE_STAT_MSG(EMC_SPINDLE_STAT_TYPE, sizeof(EMC_SPINDLE_STAT)),
    speed(0.0),
    spindle_scale(1.0),
    css_maximum(0.0),
    css_factor(1.0),
    state(0),
    direction(0),
    brake(1),
    increasing(0),
    enabled(0),
    orient_state(0),
    orient_fault(0),
    spindle_override_enabled(OFF),
    homed(OFF)
{
}

EMC_COOLANT_STAT::EMC_COOLANT_STAT()
  : EMC_COOLANT_STAT_MSG(EMC_COOLANT_STAT_TYPE, sizeof(EMC_COOLANT_STAT)),
    mist(0),
    flood(0)
{
}

EMC_STAT::EMC_STAT()
  : EMC_STAT_MSG(EMC_STAT_TYPE, sizeof(EMC_STAT)),
    debug(0)
{
}
