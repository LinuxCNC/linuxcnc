/********************************************************************
* Description: emctask.cc
*   Mode and state management for EMC_TASK class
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

#include "logutil.hh"
#include <stdio.h>
#include <stdlib.h>
#include <rtapi_string.h>	// rtapi_strlcpy()
#include <sys/stat.h>		// struct stat
#include <unistd.h>		// stat()
#include <limits.h>		// PATH_MAX
#include <dlfcn.h>
#include <memory>

#include <nml_intf/emc.hh>		// EMC NML
#include <nml_intf/emc_nml.hh>
#include <nml_intf/emcglb.h>		// EMC_INIFILE
#include "nml_intf/interpl_nml.hh"		// NML_INTERP_LIST, interp_list
#include <nml_intf/canon.hh>		// CANON_VECTOR, GET_PROGRAM_ORIGIN()
#include "rs274ngc/rs274ngc_interp.hh"	// the interpreter
#include "rs274ngc/interp_internal.hh"	// G_20, G_21
#include "nml_intf/interp_return.hh"	// INTERP_FILE_NOT_OPEN
#include <inifile.hh>

#include "task.hh"		// emcTaskCommand etc
#include "taskclass.hh"
#include "motion/motion.h"

using namespace linuxcnc;

// emcTaskUpdate() below writes one frame per subroutine call into
// EMC_TASK_STAT::callStack, so that array must be at least as long as the
// deepest nesting the interpreter allows.  The two constants live in different
// headers and this file is the only one that includes both, so the check
// belongs here.
static_assert(EMC_MAX_CALL_STACK >= INTERP_SUB_ROUTINE_LEVELS,
              "EMC_TASK_STAT::callStack cannot hold every frame the interpreter "
              "can nest; raise EMC_MAX_CALL_STACK in nml_intf/emc_nml.hh to at "
              "least INTERP_SUB_ROUTINE_LEVELS");

#define USER_DEFINED_FUNCTION_MAX_DIRS 5
#define MAX_M_DIRS (USER_DEFINED_FUNCTION_MAX_DIRS+1)
//note:the +1 is for the PROGRAM_PREFIX or default directory==nc_files

/* flag for how we want to interpret traj coord mode, as mdi or auto */
static EMC_TASK_MODE mdiOrAuto = EMC_TASK_MODE::AUTO;

InterpBase *pinterp=NULL;
#define interp (*pinterp)
setup_pointer _is = NULL; // helper for gdb hardware watchpoints FIXME

// Print error messages thrown by interpreter

static void print_interp_error(int retval)
{
    int index = 0;
    if (retval == 0) {
        return;
    }

    if (NULL != emcStatus) {
        emcStatus->task.interpreter_errcode = retval;
    }

    const std::string error_text = interp.error_text(retval);
    if (!error_text.empty()) {
        log_error("interp_error: {}\n", error_text);
    }
    emcOperatorError("%s", error_text.c_str());
    index = 0;
    if (emc_debug & EMC_DEBUG_INTERP) {
        log_info("Interpreter stack: \t");
        while (index < 5) {
            const std::string name = interp.stack_name(index);
            if (name.empty()) {
                break;
            }
            log_info(" - {} ", name);
            index++;
        }
        log_info("\n");
    }
}

/*
  format string for user-defined programs, e.g., "programs/M1%02d" means
  user-defined programs are in the programs/ directory and are named
  M1XX, where XX is a two-digit string.
*/
static char user_defined_fmt[MAX_M_DIRS][EMC_SYSTEM_CMD_LEN]; // ex: "dirname/M1%02d"

// index to directory for each user defined function:
static int user_defined_function_dirindex[USER_DEFINED_FUNCTION_NUM];

static void user_defined_add_m_code(int num, double arg1, double arg2)
{
    // num      is the m_code number, typically 00-99 corresponding to M100-M199
    char fmt[EMC_SYSTEM_CMD_LEN];
    auto system_cmd = std::make_unique<EMC_SYSTEM_CMD>();

    //we call FINISH() to flush any linked motions before the M1xx call, 
    //otherwise they would mix badly
    FINISH();
    rtapi_strxcpy(fmt, user_defined_fmt[user_defined_function_dirindex[num]]);
    rtapi_strxcat(fmt, " %f %f");
    snprintf(system_cmd->string, sizeof(system_cmd->string), fmt, num, arg1, arg2);
    interp_list.append(std::move(system_cmd));
}

int emcTaskInit()
{
    char mdir[MAX_M_DIRS][PATH_MAX];
    int num,dct,dmax;
    char path[EMC_SYSTEM_CMD_LEN];
    struct stat buf;
    IniFile inifile(emc_inifile);
    ZERO_EMC_POSE(emcStatus->task.toolOffset);

    if(!inifile) {
        return -1;
    }

    // Identify user_defined_function directories
    if (auto inistring = inifile.findString("PROGRAM_PREFIX", "DISPLAY")) {
        if (inistring->length() >= sizeof(mdir[0])) {
            log_info("[DISPLAY]PROGRAM_PREFIX too long (max len {})\n", sizeof(mdir[0]));
            return -1;
        }
        rtapi_strlcpy(mdir[0], inistring->c_str(), sizeof(mdir[0]));
    } else {
        // default dir if no PROGRAM_PREFIX
        rtapi_strlcpy(mdir[0], "nc_files", sizeof(mdir[0]));
    }
    dmax = 1; //one directory mdir[0],  USER_M_PATH specifies additional dirs

    // user can specify a list of directories for user defined functions
    // with a colon (:) separated list
    if (auto inistring = inifile.findString("USER_M_PATH", "RS274NGC")) {
        char* nextdir;
        char tmpdirs[PATH_MAX];

        for (dct=1; dct < MAX_M_DIRS; dct++) mdir[dct][0] = 0;

        if (inistring->length() >= sizeof(tmpdirs)) {
            log_info("[RS274NGC]USER_M_PATH too long (max len {})\n", sizeof(tmpdirs));
            return -1;
        }
        rtapi_strlcpy(tmpdirs, inistring->c_str(), sizeof(tmpdirs));

        char* saveptr;
        nextdir = strtok_r(tmpdirs,":", &saveptr);  // first token
        dct = 1;
        while (dct < MAX_M_DIRS) {
            if (nextdir == NULL) break; // no more tokens
            if (strlen(nextdir) >= sizeof(mdir[dct])) {
                log_info("[RS274NGC]USER_M_PATH component ({}) too long (max len {})\n",
                        nextdir, sizeof(mdir[dct]));
                return -1;
            }
            strncpy(mdir[dct], nextdir, sizeof(mdir[dct]));
            nextdir = strtok_r(NULL,":",&saveptr);
            dct++;
        }
        dmax=dct;
    }

    /* check for programs named programs/M100 .. programs/M199 and add
       any to the user defined functions list */
    for (num = 0; num < USER_DEFINED_FUNCTION_NUM; num++) {
	for (dct=0; dct < dmax; dct++) {
	    std::string expanddir;
	    if (!mdir[dct][0]) continue;
            if (inifile.TildeExpansion(mdir[dct],expanddir)) {
		log_info("emcTaskInit: TildeExpansion failed for {}, ignoring\n",
		       mdir[dct]);
            }
	    size_t ret = snprintf(path, sizeof(path), "%s/M1%02d",expanddir.c_str(),num);
	    if (ret < sizeof(path) && 0 == stat(path, &buf)) {
	        if (buf.st_mode & S_IXUSR) {
		    // set the user_defined_fmt string with dirname
		    // note the %%02d means 2 digits after the M code
		    // and we need two % to get the literal %
		    ret = snprintf(user_defined_fmt[dct], sizeof(user_defined_fmt[dct]),
			     "%s/M1%%02d", expanddir.c_str()); // update global
		    if(ret >= sizeof(user_defined_fmt[0])){
			return -EMSGSIZE; // name truncated
		    } else {
		    USER_DEFINED_FUNCTION_ADD(user_defined_add_m_code,num);
		    log_debug(EMC_DEBUG_CONFIG, "emcTaskInit: adding user-defined function {}\n",
		                          path);
	            user_defined_function_dirindex[num] = dct;
	            break; // use first occurrence found for num
		    }
	        } else {
		    log_debug(EMC_DEBUG_CONFIG, "emcTaskInit: user-defined function {} found, but not executable, so ignoring\n",
		                          path);
	        }
	    }
	}
    }

    return 0;
}

int emcTaskHalt()
{
    return 0;
}

int emcTaskStateRestore()
{
    int res = 0;
    // Do NOT restore on MDI command
    if (emcStatus->task.mode == EMC_TASK_MODE::AUTO) {
        // Validity of state tag checked within restore function
        res = pinterp->restore_from_tag(emcStatus->motion.traj.tag);
    }
    return res;
}

void emcTaskQueueTaskPlanSynchCmd()
{
    auto taskPlanSynchCmd = std::make_unique<EMC_TASK_PLAN_SYNCH>();
    emcTaskQueueCommand(std::move(taskPlanSynchCmd));
}

// The abort cleanup, interp.on_abort(), queues what puts the machine back
// in order after an abort: the plane cancelled, the overrides, what
// ON_ABORT_COMMAND does.  These are its messages in interp_list, by
// number; an abort before they have all run, a mode switch right after an
// error say, keeps them rather than throw away the cleanup.
static bool abortCleanupQueued = false;
static uint64_t abortCleanupFirst, abortCleanupEnd;

// Throw away what task has queued, all but the abort cleanup, and queue a
// resynch of the interpreter with the cleanup after it, as an abort queues
// them.
void emcTaskFlushForSynch()
{
    auto cleanup = interp_list.take(abortCleanupFirst, abortCleanupQueued ? abortCleanupEnd : 0);
    emcTaskQueueTaskPlanSynchCmd();
    interp_list.append(std::move(cleanup));
}

int emcTaskAbort()
{
    emcMotionAbort();

    // clear out the pending command
    emcTaskCommand = NULL;

    // clear out the interpreter state
    emcStatus->task.interpState = EMC_TASK_INTERP::IDLE;
    emcStatus->task.execState = EMC_TASK_EXEC::DONE;
    emcStatus->task.task_paused = 0;
    emcStatus->task.motionLine = 0;
    emcStatus->task.readLine = 0;
    emcStatus->task.command[0] = 0;
    emcStatus->task.callLevel = 0;

    stepping = 0;
    steppingWait = 0;

    // now queue up command to resynch interpreter
    emcTaskFlushForSynch();

    // without emcTaskPlanClose(), a new run command resumes at
    // aborted line-- feature that may be considered later
    {
	int was_open = taskplanopen;
	emcTaskPlanClose();
        emcTaskPlanReset();  // Flush any unflushed segments
	if (emc_debug & EMC_DEBUG_INTERP && was_open) {
	    log_info("emcTaskPlanClose() called at {}:{}\n", __FILE__,
	            __LINE__);
	}
    }

    return 0;
}

int emcTaskSetMode(EMC_TASK_MODE mode)
{
    int retval = 0;

    if (jogging_is_active()) {
        log_info("Ignoring task mode change while jogging");
        return 0;
    }

    switch (mode) {
    case EMC_TASK_MODE::MANUAL:
	// go to manual mode
        if (all_homed()) {
            emcTrajSetMode(EMC_TRAJ_MODE::TELEOP);
        } else {
            emcTrajSetMode(EMC_TRAJ_MODE::FREE);
        }
	mdiOrAuto = EMC_TASK_MODE::AUTO;	// we'll default back to here
	break;

    case EMC_TASK_MODE::MDI:
	// go to mdi mode
	emcTrajSetMode(EMC_TRAJ_MODE::COORD);
	emcTaskAbort();
	emcTaskPlanSynch();
	mdiOrAuto = EMC_TASK_MODE::MDI;
	break;

    case EMC_TASK_MODE::AUTO:
	// go to auto mode
	emcTrajSetMode(EMC_TRAJ_MODE::COORD);
	emcTaskAbort();
	emcTaskPlanSynch();
	mdiOrAuto = EMC_TASK_MODE::AUTO;
	break;

    default:
	retval = -1;
	break;
    }

    return retval;
}

int emcTaskSetState(EMC_TASK_STATE state)
{
    int t;
    int retval = 0;

    switch (state) {
    case EMC_TASK_STATE::OFF:
        emcMotionAbort();
	// turn the machine servos off-- go into READY state
    for (t = 0; t < emcStatus->motion.traj.spindles; t++)  emcSpindleAbort(t);
	emcTrajDisable();
	emcIoAbort(EMC_ABORT::TASK_STATE_OFF);
    emcCoolantFloodOff();//TODO: race here
	emcTaskAbort();
    emcJointUnhome(-2); // only those joints which are volatile_home
	emcAbortCleanup(EMC_ABORT::TASK_STATE_OFF);
	emcTaskPlanSynch();
	break;

    case EMC_TASK_STATE::ON:
	// turn the machine servos on
	emcTrajEnable();
    emcCoolantFloodOff();//TODO: race here
	break;

    case EMC_TASK_STATE::ESTOP_RESET:
	// a machine that is on has no E-stop to reset; the abort below
	// would only stop whatever it is doing
	if (emcStatus->motion.traj.enabled && !emcStatus->io.aux.estop) {
	    break;
	}
	// reset the estop
	emcAuxEstopOff();
	emcCoolantFloodOff();//TODO: race here
	emcTaskAbort();
        emcIoAbort(EMC_ABORT::TASK_STATE_ESTOP_RESET);
    for (t = 0; t < emcStatus->motion.traj.spindles; t++) emcSpindleAbort(t);
	emcAbortCleanup(EMC_ABORT::TASK_STATE_ESTOP_RESET);
	emcTaskPlanSynch();
	break;

    case EMC_TASK_STATE::ESTOP:
        emcMotionAbort();
	for (t = 0; t < emcStatus->motion.traj.spindles; t++) emcSpindleAbort(t);
	// go into estop-- do both IO estop and machine servos off
	emcAuxEstopOn();
	emcTrajDisable();
    emcCoolantFloodOff();//TODO: race here
	emcTaskAbort();
        emcIoAbort(EMC_ABORT::TASK_STATE_ESTOP);
	for (t = 0; t < emcStatus->motion.traj.spindles; t++) emcSpindleAbort(t);
        emcJointUnhome(-2); // only those joints which are volatile_home
	emcAbortCleanup(EMC_ABORT::TASK_STATE_ESTOP);
	emcTaskPlanSynch();
	break;

    default:
	retval = -1;
	break;
    }

    return retval;
}

// WM access functions

/*
  determineMode()

  Looks at mode of subsystems, and returns associated mode

  Depends on traj mode, and mdiOrAuto flag

  traj mode   mdiOrAuto     task mode
  ---------   ---------     ---------
  FREE        XXX           MANUAL
  TELEOP      XXX           MANUAL
  COORD       MDI           MDI
  COORD       AUTO          AUTO
  */
EMC_TASK_MODE determineMode()
{
    if (emcStatus->motion.traj.mode == EMC_TRAJ_MODE::FREE) {
        return EMC_TASK_MODE::MANUAL;
    }
    if (emcStatus->motion.traj.mode == EMC_TRAJ_MODE::TELEOP) {
        return EMC_TASK_MODE::MANUAL;
    }
    // for EMC_TRAJ_MODE::COORD
    return mdiOrAuto;
}

/*
  determineState()

  Looks at state of subsystems, and returns associated state

  Depends on traj enabled, io estop, and desired task state

  traj enabled   io estop      state
  ------------   --------      -----
  DISABLED       ESTOP         ESTOP
  ENABLED        ESTOP         ESTOP
  DISABLED       OUT OF ESTOP  ESTOP_RESET
  ENABLED        OUT OF ESTOP  ON
  */
static EMC_TASK_STATE determineState()
{
    if (emcStatus->io.aux.estop) {
	return EMC_TASK_STATE::ESTOP;
    }

    if (!emcStatus->motion.traj.enabled) {
	return EMC_TASK_STATE::ESTOP_RESET;
    }

    return EMC_TASK_STATE::ON;
}

static int waitFlag = 0;

// Apply the length offset that was in effect when LinuxCNC was last stopped,
// with the length the tool table has now.
static void restore_tool_offset()
{
    if (task_methods->missing_tool) {
	emcOperatorError(gettext("The last tool, T%d, is not in the tool table: starting with no tool"),
			 task_methods->missing_tool);
	task_methods->missing_tool = 0;
    }
    int toolno = task_methods->last_offset_tool;
    task_methods->last_offset_tool = 0;  // at startup only
    if (toolno == 0) return;
    if (toolno < 0 || task_methods->tools->locate(toolno) == ToolTable::NOT_FOUND) {
	emcOperatorError(gettext("The last tool length offset cannot be restored: starting with G49"));
	return;
    }
    std::string code = "G43 H" + std::to_string(toolno);
    interp.set_in_startup_code(true);
    int retval = interp.execute(code.c_str());
    interp.set_in_startup_code(false);
    if (retval > INTERP_MIN_ERROR) print_interp_error(retval);
}

int emcTaskPlanInit()
{
    if(!pinterp) {
	IniFile inifile(emc_inifile);
        if(inifile) {
            if(auto inistring = inifile.findString("INTERPRETER", "TASK")) {
                pinterp = interp_from_shlib(inistring->c_str());
                fprintf(stderr, "interp_from_shlib() -> %p\n", pinterp);
                if (!pinterp) {
                    fprintf(stderr, "failed to load [TASK]INTERPRETER (%s)\n", inistring->c_str());
                    return -1;
                }
            }
        }
    }
    if(!pinterp) {
        pinterp = new Interp;
    }

    Interp *i = dynamic_cast<Interp*>(pinterp);
    if(i) _is = &i->_setup; // FIXME
    else  _is = NULL;
    interp.ini_load(emc_inifile);
    waitFlag = 0;

    int retval = interp.init();
    // In task, enable M99 main program endless looping
    interp.set_loop_on_main_m99(true);
    if (retval > INTERP_MIN_ERROR) {  // I'd think this should be fatal.
	print_interp_error(retval);
    } else {
	// before the startup code, which has the last word
	restore_tool_offset();
	if (0 != rs274ngc_startup_code[0]) {
	    // the startup code runs before the main loop can service a
	    // drain-and-assert wait, so a kinematics switch there must not
	    // ask for one
	    interp.set_in_startup_code(true);
	    retval = interp.execute(rs274ngc_startup_code);
	    while (retval == INTERP_EXECUTE_FINISH) {
		retval = interp.execute(NULL);
	    }
	    interp.set_in_startup_code(false);
	    if (retval > INTERP_MIN_ERROR) {
		print_interp_error(retval);
	    }
	}
    }

    log_debug(EMC_DEBUG_INTERP, "emcTaskPlanInit() returned {}\n", retval);

    return retval;
}

int emcTaskPlanSetWait()
{
    waitFlag = 1;

    log_debug(EMC_DEBUG_INTERP, "emcTaskPlanSetWait() called\n");

    return 0;
}

int emcTaskPlanIsWait()
{
    return waitFlag;
}

int emcTaskPlanClearWait()
{
    waitFlag = 0;

    log_debug(EMC_DEBUG_INTERP, "emcTaskPlanClearWait() called\n");

    return 0;
}

int emcTaskPlanSetOptionalStop(bool state)
{
    SET_OPTIONAL_PROGRAM_STOP(state);
    return 0;
}

int emcTaskPlanSetBlockDelete(bool state)
{
    SET_BLOCK_DELETE(state);
    return 0;
}

int emcTaskPlanSynch()
{
    int retval = interp.synch();
    if (retval == INTERP_ERROR) {
        emcTaskAbort();
    }

    log_debug(EMC_DEBUG_INTERP, "emcTaskPlanSynch() returned {}\n", retval);

    return retval;
}

void emcTaskPlanExit()
{
    if (pinterp != NULL) {
        interp.exit();
    }
    EXIT_CANON();
}

int emcTaskPlanOpen(const char *file)
{
    if (emcStatus != NULL) {
	emcStatus->task.motionLine = 0;
	emcStatus->task.currentLine = 0;
	emcStatus->task.readLine = 0;
    }

    int retval = interp.open(file);
    if (retval > INTERP_MIN_ERROR) {
	print_interp_error(retval);
	return retval;
    }
    taskplanopen = 1;

    log_debug(EMC_DEBUG_INTERP, "emcTaskPlanOpen({}) returned {}\n", file, retval);

    return retval;
}

int emcTaskPlanRead()
{
    int retval = interp.read();
    if (retval == INTERP_FILE_NOT_OPEN) {
	if (emcStatus->task.file[0] != 0) {
	    retval = interp.open(emcStatus->task.file);
	    if (retval > INTERP_MIN_ERROR) {
		print_interp_error(retval);
	    }
	    retval = interp.read();
	}
    }
    if (retval > INTERP_MIN_ERROR) {
	print_interp_error(retval);
    }
    
    log_debug(EMC_DEBUG_INTERP, "emcTaskPlanRead() returned {}\n", retval);
    
    return retval;
}

int emcTaskPlanExecute(const char *command)
{
    int inpos = emcStatus->motion.traj.inpos;	// 1 if in position, 0 if not.

    if (command != NULL) {		// Command is 0 if in AUTO mode, non-null if in MDI mode.
	// Don't sync if not in position.
	if ((*command != 0) && (inpos)) {
	    interp.synch();
	}
    }
    int retval = interp.execute(command);
    if (retval > INTERP_MIN_ERROR) {
	print_interp_error(retval);
    }
    if(command != NULL) {
	FINISH();
    }

    log_debug(EMC_DEBUG_INTERP, "emcTaskPlanExecute(0) return {}\n", retval);

    return retval;
}

int emcTaskPlanExecute(const char *command, int line_number)
{
    int retval = interp.execute(command, line_number);
    if (retval > INTERP_MIN_ERROR) {
	print_interp_error(retval);
    }
    if(command != NULL) { // this means MDI
	FINISH();
    }

    log_debug(EMC_DEBUG_INTERP, "emcTaskPlanExecute({}) returned {}\n",
                                command ? command : "(null)", retval);

    return retval;
}

int emcTaskPlanClose()
{
    int retval = interp.close();
    if (retval > INTERP_MIN_ERROR) {
	print_interp_error(retval);
    }

    taskplanopen = 0;
    return retval;
}

int emcTaskPlanReset()
{
    int retval = interp.reset();
    if (retval > INTERP_MIN_ERROR) {
	print_interp_error(retval);
    }

    return retval;
}

int emcTaskPlanLine()
{
    int retval = interp.line();
    
    log_debug(EMC_DEBUG_INTERP, "emcTaskPlanLine() returned {}\n", retval);

    return retval;
}

int emcTaskPlanLevel()
{
    int retval = interp.call_level();

    log_debug(EMC_DEBUG_INTERP, "emcTaskPlanLevel() returned {}\n", retval);

    return retval;
}

int emcTaskPlanCommand(char *cmd)
{
    // cmd is the LINELEN array emcStatus->task.command
    const std::string command = interp.command();
    strncpy(cmd, command.c_str(), LINELEN - 1);
    cmd[LINELEN - 1] = 0;

    log_debug(EMC_DEBUG_INTERP, "emcTaskPlanCommand({}) called. (line_number={})\n",
                       cmd, emcStatus->task.readLine);

    return 0;
}

int emcTaskUpdate(EMC_TASK_STAT * stat)
{
    stat->mode = determineMode();
    EMC_TASK_STATE oldstate = stat->state;
    stat->state = determineState();

    if(oldstate == EMC_TASK_STATE::ON && oldstate != stat->state) {
	emcTaskAbort();
    for (int s = 0; s < emcStatus->motion.traj.spindles; s++) emcSpindleAbort(s);
        emcIoAbort(EMC_ABORT::TASK_STATE_NOT_ON);
        emcAbortCleanup(EMC_ABORT::TASK_STATE_NOT_ON);
    }

    // execState set in main
    // interpState set in main
    if (emcStatus->motion.traj.id > 0) {
	stat->motionLine = emcStatus->motion.traj.id;
    }
    // currentLine set in main
    // readLine set in main

    rtapi_strxcpy(stat->file, interp.file().c_str());

    // Report the subroutine call stack of the move motion is executing, not the
    // one the interpreter has read ahead to -- those are decoupled by up to
    // [TASK]INTERP_MAX_LEN queued canon commands.  The executing move's StateTag
    // carries a call-stack node id that the interpreter can still resolve, so
    // depth and frames always describe the same point in the program.
    {
        // The tag keeps the last executed move's value after the queue drains,
        // the same way motionLine does, which avoids flicker between moves.  But
        // once the interpreter is idle the program is over (or was aborted) and
        // there is no longer a move to report a stack for.
        int node_id = (stat->interpState == EMC_TASK_INTERP::IDLE)
            ? 0
            : emcStatus->motion.traj.tag.fields[GM_FIELD_CALL_STACK_ID];
        int lvl = interp.resolve_call_stack_depth(node_id);
        if (lvl < 0) lvl = 0;
        if (lvl > EMC_MAX_CALL_STACK) lvl = EMC_MAX_CALL_STACK;

        for (int i = 0; i < lvl; i++) {
            const char *filename = "";
            const char *subname = "";
            int line = 0;
            if (interp.resolve_call_stack_frame(node_id, i, &filename, &subname,
                                                &line) != 0) {
                // id aged out of the ring mid-walk: report no stack at all
                // rather than a partial one against a full depth
                lvl = 0;
                break;
            }
            rtapi_strxcpy(stat->callStack[i].filename, filename);
            rtapi_strxcpy(stat->callStack[i].subname, subname);
            stat->callStack[i].line = line;
        }

        stat->callLevel = lvl;
        // Clear the entries above callLevel so this process does not go on
        // holding the file names of subroutines that have already returned.
        // Only this copy is cleared: those entries are never sent over NML
        // (EMC_TASK_STAT::update() in emc.cc), so a GUI still has whatever it
        // read last and must use only the first callLevel entries.
        for (int i = lvl; i < EMC_MAX_CALL_STACK; i++)
            stat->callStack[i] = EmcCallFrame{};
    }
    // command set in main

    // update active G and M codes
    // Start by assuming that we can't unpack a state tag from motion
    int res_state = INTERP_ERROR;
    if (emcStatus->task.interpState != EMC_TASK_INTERP::IDLE) {
        res_state = interp.active_modes(&stat->activeGCodes[0],
					&stat->activeMCodes[0],
					&stat->activeSettings[0],
					emcStatus->motion.traj.tag);
	if (res_state != INTERP_ERROR) {
            rtapi_strxcpy(stat->file, emcStatus->motion.traj.tag.filename);
        //    stat->currentLine = emcStatus->motion.traj.tag.fields[0];
	}
    } 
    // If we get an error from trying to unpack from the motion state, always
    // use interp's internal state, so the active state is never out of date
    if (emcStatus->task.mode != EMC_TASK_MODE::AUTO ||
	res_state == INTERP_ERROR) {
        interp.active_g_codes(&stat->activeGCodes[0]);
        interp.active_m_codes(&stat->activeMCodes[0]);
        interp.active_settings(&stat->activeSettings[0]);
    }

    // program_units follows the active G20/G21 above, so it describes the
    // same point in the program as gcodes does: the executing move while a
    // program runs, the interpreter otherwise.  Canon also sets it as the
    // interpreter reads ahead, which alone reported a G20 read ahead of a
    // still-running G21 move (issue #3627).  Canon's value stays when the
    // interpreter reports no G20/G21 at all (canterp).
    if (stat->activeGCodes[5] == G_20)
        stat->programUnits = CANON_UNITS_INCHES;
    else if (stat->activeGCodes[5] == G_21)
        stat->programUnits = CANON_UNITS_MM;

    //update state of optional stop
    stat->optional_stop_state = GET_OPTIONAL_PROGRAM_STOP();
    
    //update state of block delete
    stat->block_delete_state = GET_BLOCK_DELETE();

    extern uint64_t task_beat;  // Main loop heartbeat in emctaskmain.cc
    stat->taskbeat = task_beat;

    return 0;
}

int emcAbortCleanup(EMC_ABORT reason, const char *message)
{
    abortCleanupFirst = interp_list.next_number();
    int status = interp.on_abort((int)reason,message);
    abortCleanupEnd = interp_list.next_number();
    abortCleanupQueued = true;
    if (status > INTERP_MIN_ERROR)
	print_interp_error(status);
    return status;
}

// once a cycle: the cleanup is done once task has run all it queued
void emcAbortCleanupCheck()
{
    if (abortCleanupQueued && interp_list.len() == 0 && emcTaskCommand == NULL) {
        abortCleanupQueued = false;
    }
}
