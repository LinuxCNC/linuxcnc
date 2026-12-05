/********************************************************************
* Description: emctaskmain.cc
*   Main program for EMC task level
*
*   Derived from a work by Fred Proctor & Will Shackleford
*
* Author:
* License: GPL Version 2
* System: Linux
*
* Copyright (c) 2004 All rights reserved.
*
********************************************************************/
/*
  Principles of operation:

  1.  The main program calls emcTaskPlan() and emcTaskExecute() cyclically.

  2.  emcTaskPlan() reads the new command, and decides what to do with
  it based on the mode (manual, auto, mdi) or state (estop, on) of the
  machine. Many of the commands just go out immediately to the
  subsystems (motion and IO). In auto mode, the interpreter is called
  and as a result the interp_list is appended with NML commands.

  3.  emcTaskExecute() executes a big switch on execState. If it's done,
  it gets the next item off the interp_list, and sets execState to the
  preconditions for that. These preconditions include waiting for motion,
  waiting for IO, etc. Once they are satisfied, it issues the command, and
  sets execState to the postconditions. Once those are satisfied, it gets
  the next item off the interp_list, and so on.

  4.  preconditions and postconditions are only looked at in conjunction
  with commands on the interp_list. Immediate commands won't have any
  pre- or postconditions associated with them looked at.

  5.  At this point, nothing in this file adds anything to the interp_list.
  This could change, for example, when defining pre- and postconditions for
  jog or home commands. If this is done, make sure that the corresponding
  abort command clears out the interp_list.

  6. Single-stepping is handled in checkPreconditions() as the first
  condition. If we're in single-stepping mode, as indicated by the
  variable 'stepping', we set the state to waiting-for-step. This
  polls on the variable 'steppingWait' which is reset to zero when a
  step command is received, and set to one when the command is
  issued.
  */

#include "logutil.hh"
#include <stdio.h>		// vsprintf()
#include <string.h>		// strcpy()
#include <stdarg.h>		// va_start()
#include <stdlib.h>		// exit()
#include <signal.h>		// signal(), SIGINT
#include <float.h>		// DBL_MAX
#include <sys/types.h>		// pid_t
#include <unistd.h>		// fork()
#include <sys/wait.h>		// waitpid(), WNOHANG, WIFEXITED
#include <ctype.h>		// isspace()
#include <cmath>                // cos(), sin()
#include <algorithm>            // std::equal(), std::copy()
#include <libintl.h>
#include <locale.h>
#include "motion/usrmotintf.h"
#include <rtapi_string.h>	// rtapi_strlcpy()
#include "tooldata/tooldata.hh"

#if 0
// Enable this to niftily trap floating point exceptions for debugging
#include <fpu_control.h>
fpu_control_t __fpu_control = _FPU_IEEE & ~(_FPU_MASK_IM | _FPU_MASK_ZM | _FPU_MASK_OM);
#endif

#include "config.h"
#include <rcs_status.hh>		// enum class RCS_STATUS
#include <nml_intf/emc.hh>		// EMC NML
#include <nml_intf/emc_nml.hh>
#include <nml_intf/canon.hh>		// CANON_TOOL_TABLE stuff
#include <inifile.hh>
#include "usr_intf/mapini.hh"
#include "nml_intf/interpl_nml.hh"		// NML_INTERP_LIST, interp_list
#include <nml_intf/emcglb.h>		// EMC_INIFILE,NMLFILE, EMC_TASK_CYCLE_TIME
#include "nml_intf/interp_return.hh"	// public interpreter return values
#include "rs274ngc/interp_internal.hh"	// interpreter private definitions
#include <libnml/nml/nml_oi.hh>
#include "timeutil.hh"
#include "task.hh"		// emcTaskCommand etc
#include "taskclass.hh"
#include "motion/motion.h"             // EMCMOT_ORIENT_*
#include "ini/inihal.hh"

using namespace linuxcnc;
using namespace std::chrono_literals;

static emcmot_config_t emcmotConfig;

/* time after which the user interface is declared dead
 * because it wouldn't read any more messages
 */
#define DEFAULT_EMC_UI_TIMEOUT 5.0


// NML channels
static RCS_CMD_CHANNEL *emcCommandBuffer = NULL;
static RCS_STAT_CHANNEL *emcStatusBuffer = NULL;
static NML *emcErrorBuffer = NULL;

// NML command channel data pointer
static RCS_CMD_MSG *emcCommand = NULL;

// global EMC status
EMC_STAT *emcStatus = NULL;

// timer stuff
static linuxcnc::CyclicTimer *timer = NULL;

// flag signifying that INI file [TASK] CYCLE_TIME is <= 0.0, so
// we should not delay at all between cycles. This means also that
// the EMC_TASK_CYCLE_TIME global will be set to the measured cycle
// time each cycle, in case other code references this.
static int emcTaskNoDelay = 0;
// flag signifying that on the next loop, there should be no delay.
// this is set when transferring trajectory data from userspace to kernel
// space, and reset otherwise.
static int emcTaskEager = 0;

static int no_force_homing = 0; // forces the user to home first before allowing MDI and Program run
//can be overridden by [TRAJ]NO_FORCE_HOMING=1

// delay counter
static double taskExecDelayTimeout = 0.0;

// emcTaskIssueCommand issues command immediately
static int emcTaskIssueCommand(NMLmsg * cmd);

// pending command to be sent out by emcTaskExecute()
std::unique_ptr<NMLmsg> emcTaskCommand;

// signal handling code to stop main loop
volatile int done;
static int emctask_shutdown(void);
extern void backtrace(int signo);
int _task = 1; // control preview behaviour when remapping
static int joints = 0;
uint64_t task_beat = 0;  // Task's main loop heartbeat counter

// for operator display on iocontrol signalling a toolchanger fault if io.fault is set
// %d receives io.reason
static const char *io_error = "toolchanger error %d";

extern void setup_signal_handlers(); // backtrace, gdb-in-new-window supportx

int all_homed(void) {
    for (int i = 0; i < emcStatus->motion.traj.joints; i++) {
        if(!emcStatus->motion.joint[i].homed) // XXX
            return 0;
    }
    return 1;
}

bool jogging_is_active(void) {
    return emcStatus->motion.jogging_active;
}

void emctask_quit(int sig)
{
    // set main's done flag
    done = 1;
    // restore signal handler
    signal(sig, emctask_quit);
}

/* make sure at least space bytes are available on
 * error channel; wait a bit to drain if needed
 */
int emcErrorBufferOKtoWrite(int space, const char *caller)
{
    // check channel for validity
    if (emcErrorBuffer == NULL)
	return -1;
    if (!emcErrorBuffer->valid())
	return -1;

    double send_errorchan_timout = etime() + DEFAULT_EMC_UI_TIMEOUT;

    while (etime() < send_errorchan_timout) {
	if (emcErrorBuffer->get_space_available() < space) {
	    esleep(10ms);
	    continue;
	} else {
	    break;
	}
    }
    if (etime() >= send_errorchan_timout) {
	log_debug(EMC_DEBUG_TASK_ISSUE, "timeout waiting for error channel to drain, caller=`{}' request={}\n", caller, space);
	return -1;
    } else {
	// printf("--- %d bytes available after %f seconds\n", space, etime() - send_errorchan_timout + DEFAULT_EMC_UI_TIMEOUT);
    }
    return 0;
}


// implementation of EMC error logger
static int emcOperatorErrorV(bool echo, const char *fmt, va_list ap)
{
    EMC_OPERATOR_ERROR error_msg;

    if ( emcErrorBufferOKtoWrite(sizeof(error_msg) * 2, "emcOperatorError"))
	return -1;

    if (NULL == fmt) {
	return -1;
    }
    if (0 == *fmt) {
	return -1;
    }
    // prepend error code, leave off 0 ad-hoc code
    error_msg.error[0] = 0;
    // append error string
    vsnprintf(&error_msg.error[strlen(error_msg.error)],
	      sizeof(error_msg.error) - strlen(error_msg.error), fmt, ap);

    // force a NULL at the end for safety
    error_msg.error[LINELEN - 1] = 0;

    // an error is one line: the GUI and the echo below end it
    size_t n = strlen(error_msg.error);
    while (n > 0 && error_msg.error[n - 1] == '\n')
	error_msg.error[--n] = 0;

    // write it
    if (echo) {
	log_info("{}\n", error_msg.error);
    }
    return emcErrorBuffer->write(error_msg);
}

int emcOperatorError(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int retval = emcOperatorErrorV(true, fmt, ap);
    va_end(ap);
    return retval;
}

/* Same, but without echoing to the console. For an error that has already
   been printed elsewhere: motion's reportError() both queues the message
   here and prints it through the RTAPI handler, so relaying it would show
   it twice. */
int emcOperatorErrorNoEcho(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int retval = emcOperatorErrorV(false, fmt, ap);
    va_end(ap);
    return retval;
}

int emcOperatorText(const char *fmt, ...)
{
    EMC_OPERATOR_TEXT text_msg;
    va_list ap;

    if ( emcErrorBufferOKtoWrite(sizeof(text_msg) * 2, "emcOperatorText"))
	return -1;

    // write args to NML message (ignore int text code)
    va_start(ap, fmt);
    vsnprintf(text_msg.text, sizeof(text_msg.text), fmt, ap);
    va_end(ap);

    // force a NULL at the end for safety
    text_msg.text[LINELEN - 1] = 0;

    // write it
    return emcErrorBuffer->write(text_msg);
}

int emcOperatorDisplay(const char *fmt, ...)
{
    EMC_OPERATOR_DISPLAY display_msg;
    va_list ap;

    if ( emcErrorBufferOKtoWrite(sizeof(display_msg) * 2, "emcOperatorDisplay"))
	return -1;

    // write args to NML message (ignore int display code)
    va_start(ap, fmt);
    vsnprintf(display_msg.display, sizeof(display_msg.display), fmt, ap);
    va_end(ap);

    // force a NULL at the end for safety
    display_msg.display[LINELEN - 1] = 0;

    // write it
    return emcErrorBuffer->write(display_msg);
}

/*
  handling of EMC_SYSTEM_CMD
 */

/* convert string to arg/argv set */

static int argvize(const char *src, char *dst, char *argv[], int len)
{
    char *bufptr;
    int argvix;
    char inquote;
    char looking;

    snprintf(dst, len, "%s", src);
    bufptr = dst;
    inquote = 0;
    argvix = 0;
    looking = 1;

    while (0 != *bufptr) {
	if (*bufptr == '"') {
	    *bufptr = 0;
	    if (inquote) {
		inquote = 0;
		looking = 1;
	    } else {
		inquote = 1;
	    }
	} else if (isspace(*bufptr) && !inquote) {
	    looking = 1;
	    *bufptr = 0;
	} else if (looking) {
	    looking = 0;
	    argv[argvix] = bufptr;
	    argvix++;
	}
	bufptr++;
    }

    argv[argvix] = NULL;		// null-terminate the argv list

    return argvix;
}

static pid_t emcSystemCmdPid = 0;

int emcSystemCmd(char *s)
{
    char buffer[EMC_SYSTEM_CMD_LEN];
    char *argv[EMC_SYSTEM_CMD_LEN / 2 + 1];

    if (0 != emcSystemCmdPid) {
	// something's already running, and we can only handle one
	log_debug(EMC_DEBUG_TASK_ISSUE, "emcSystemCmd: abandoning process {}, running ``{}''\n",
	                          emcSystemCmdPid, s);
    }

    emcSystemCmdPid = fork();

    if (-1 == emcSystemCmdPid) {
	// we're still the parent, with no child created
	log_debug(EMC_DEBUG_TASK_ISSUE, "system command ``{}'' can't be executed\n", s);
	return -1;
    }

    if (0 == emcSystemCmdPid) {
	// we're the child
	// convert string to argc/argv
	argvize(s, buffer, argv, EMC_SYSTEM_CMD_LEN);
	execvp(argv[0], argv);
	// if we get here, we didn't exec
	log_debug(EMC_DEBUG_TASK_ISSUE, "emcSystemCmd: can't execute ``{}''\n", s);
	exit(-1);
    }
    // else we're the parent
    return 0;
}

// shorthand typecasting ptrs
static EMC_JOINT_HALT *joint_halt_msg;
static EMC_JOINT_HOME *home_msg;
static EMC_JOINT_UNHOME *unhome_msg;
static EMC_JOG_CONT *jog_cont_msg;
static EMC_JOG_STOP *jog_stop_msg;
static EMC_JOG_INCR *jog_incr_msg;
static EMC_JOG_ABS *jog_abs_msg;
static EMC_JOINT_SET_BACKLASH *set_backlash_msg;
static EMC_JOINT_SET_HOMING_PARAMS *set_homing_params_msg;
static EMC_JOINT_SET_FERROR *set_ferror_msg;
static EMC_JOINT_SET_MIN_FERROR *set_min_ferror_msg;
static EMC_JOINT_SET_MAX_POSITION_LIMIT *set_max_limit_msg;
static EMC_JOINT_SET_MIN_POSITION_LIMIT *set_min_limit_msg;
static EMC_JOINT_OVERRIDE_LIMITS *joint_lim_msg;
//static EMC_JOINT_SET_OUTPUT *axis_output_msg;
static EMC_JOINT_LOAD_COMP *joint_load_comp_msg;
//static EMC_AXIS_SET_STEP_PARAMS *set_step_params_msg;

static EMC_TRAJ_SET_SCALE *emcTrajSetScaleMsg;
static EMC_TRAJ_SET_RAPID_SCALE *emcTrajSetRapidScaleMsg;
static EMC_TRAJ_SET_MAX_VELOCITY *emcTrajSetMaxVelocityMsg;
static EMC_TRAJ_SET_SPINDLE_SCALE *emcTrajSetSpindleScaleMsg;
static EMC_TRAJ_SET_VELOCITY *emcTrajSetVelocityMsg;
static EMC_TRAJ_SET_ACCELERATION *emcTrajSetAccelerationMsg;
static EMC_TRAJ_LINEAR_MOVE *emcTrajLinearMoveMsg;
static EMC_TRAJ_CIRCULAR_MOVE *emcTrajCircularMoveMsg;
static EMC_TRAJ_DELAY *emcTrajDelayMsg;
static EMC_TRAJ_SET_TERM_COND *emcTrajSetTermCondMsg;
static EMC_TRAJ_SET_SPINDLESYNC *emcTrajSetSpindlesyncMsg;

// These classes are commented out because the compiler
// complains that they are "defined but not used".
//static EMC_MOTION_SET_AOUT *emcMotionSetAoutMsg;
//static EMC_MOTION_SET_DOUT *emcMotionSetDoutMsg;

// G28.2 sequencing state (see EMC_TASK_EXEC::WAITING_FOR_HOMING):
// homing only actually runs while motion is in FREE mode (control.c only
// calls do_homing() there), so a queued home triggered from a program or
// MDI while running in TELEOP/COORD would otherwise silently stall. We dip
// motion into FREE for the duration and restore whatever mode it was in
// before, invisibly to the task-level MDI/AUTO/MANUAL state
// (mdiOrAuto is untouched) -- same principle as multichannel-DESIGN.txt's
// "channel sessions do NOT flip the global teleop mode" for the analogous
// per-channel-homing problem.
static int homingWaitJoint = -1;         // joint (-1 = all) we're waiting on
static bool homingWaiting = false;       // true while EMC_TASK_EXEC::WAITING_FOR_HOMING is active
static bool homingStarted = false;       // true once we've observed .homing go true at least once
static double homingIssueTime = 0.0;     // etime() when issued, for the start-timeout below
static unsigned int homingRunsAtIssue = 0; // motion's homing_runs before the home was issued
// Some motion-side guards (e.g. "must be in joint mode to home",
// motion.homing-inhibit, already-homing) reject with reportError() and a
// bare return, without setting commandStatus to a failure -- so a rejected
// home can look identical to an accepted one at the retval/NML level. Give
// it this long to actually start (.homing go true) before treating it as
// rejected; once started, there is no further timeout (real homing cycles
// vary widely in duration, same as a GUI just watching .homing/.homed).
static const double HOMING_START_TIMEOUT = 2.0;
static EMC_TRAJ_MODE homingPriorMode = EMC_TRAJ_MODE::FREE; // mode to restore on success
// True only while emcTaskExecute() is issuing a command taken off the
// interp_list. emcTaskIssueCommand() serves both that queued path and the
// immediate commands emcTaskPlan() sends straight through (the GUI's Home
// button, halui, linuxcncrsh), and only the queued path is followed by
// emcTaskCheckPostconditions() -- so only the queued path can ever reach
// EMC_TASK_EXEC::WAITING_FOR_HOMING to undo the FREE-mode dip and restore the
// previous trajectory mode. Dipping on an immediate command would therefore
// strand the machine in FREE for good. Gate the sequencing on this flag so
// an immediate home keeps its original pass-through behaviour.
static bool issuingQueuedCommand = false;

// Set when a queued MDI failed in the interpreter: that failure has aborted
// and cleaned up already, so emcTaskExecute() must not abort a second time,
// which would drop the MDI sent after it and run ON_ABORT_COMMAND twice.
static bool queuedMdiAborted = false;

static EMC_SPINDLE_SPEED *spindle_speed_msg;
static EMC_SPINDLE_ORIENT *spindle_orient_msg;
static EMC_SPINDLE_WAIT_ORIENT_COMPLETE *wait_spindle_orient_complete_msg;
static EMC_SPINDLE_ON *spindle_on_msg;
static EMC_SPINDLE_OFF *spindle_off_msg;
static EMC_SPINDLE_BRAKE_ENGAGE *spindle_brake_engage_msg;
static EMC_SPINDLE_BRAKE_RELEASE *spindle_brake_release_msg;
static EMC_SPINDLE_INCREASE *spindle_increase_msg;
static EMC_SPINDLE_DECREASE *spindle_decrease_msg;
static EMC_SPINDLE_CONSTANT *spindle_constant_msg;
static EMC_TOOL_PREPARE *tool_prepare_msg;
static EMC_TOOL_LOAD_TOOL_TABLE *load_tool_table_msg;
static EMC_TOOL_SET_OFFSET *emc_tool_set_offset_msg;
static EMC_TOOL_SET_NUMBER *emc_tool_set_number_msg;
static EMC_TASK_SET_MODE *mode_msg;
static EMC_TASK_SET_STATE *state_msg;
static EMC_TASK_PLAN_RUN *run_msg;
static EMC_TASK_PLAN_EXECUTE *execute_msg;
static EMC_TASK_PLAN_OPEN *open_msg;
static EMC_TASK_PLAN_SET_OPTIONAL_STOP *os_msg;
static EMC_TASK_PLAN_SET_BLOCK_DELETE *bd_msg;

static EMC_AUX_INPUT_WAIT *emcAuxInputWaitMsg;
static int emcAuxInputWaitType = 0;
static int emcAuxInputWaitIndex = -1;

static EMC_TRAJ_SELECT_KINS *kSwitch_msg;

// commands we compose here
static EMC_TASK_PLAN_RUN taskPlanRunCmd;	// 16-Aug-1999 FMP
//static EMC_TASK_PLAN_INIT taskPlanInitCmd;
//static EMC_TASK_PLAN_SYNCH taskPlanSynchCmd;
extern void emcTaskQueueTaskPlanSynchCmd();

static EMC_TASK_INTERP interpResumeState = EMC_TASK_INTERP::IDLE;
static int programStartLine = 0;	// which line to run program from
// how long the interp list can be

int stepping = 0;
int steppingWait = 0;
static int steppedLine = 0;

// Variables to handle MDI call interrupts
// Depth of call level before interrupted MDI call
static int mdi_execute_level = -1;
// Schedule execute(0) command
static int mdi_execute_next = 0;
// Wait after interrupted command
static int mdi_execute_wait = 0;
// Side queue to store MDI commands
static NML_INTERP_LIST mdi_execute_queue;

// MDI input queue
static NML_INTERP_LIST mdi_input_queue;
#define  MAX_MDI_QUEUE 10
static int max_mdi_queued_commands = MAX_MDI_QUEUE;

/*
  checkInterpList(NML_INTERP_LIST *il, EMC_STAT *stat) takes a pointer
  to an interpreter list and a pointer to the EMC status, pops each NML
  message off the list, and checks it against limits, resource availability,
  etc. in the status.

  It returns 0 if all messages check out, -1 if any of them fail. If one
  fails, the rest of the list is not checked.
 */
static int checkInterpList(NML_INTERP_LIST * il, EMC_STAT * /*stat*/)
{
    while (il->len() > 0) {
	auto cmd = il->get();

	switch (cmd->_type) {

	case EMC_OPERATOR_ERROR_TYPE: {
	    auto error_msg = static_cast<EMC_OPERATOR_ERROR*>(cmd.get());
    	    emcOperatorError("%s", error_msg->error);
    	    break;
	}

	//FIXME: there was limit checking tests below, see if they were needed
	case EMC_TRAJ_LINEAR_MOVE_TYPE:
	    break;

	case EMC_TRAJ_JOINT_MOVE_TYPE:
	    break;

	case EMC_TRAJ_CIRCULAR_MOVE_TYPE:
	    break;

	default:
	    break;
	}
    }

    return 0;
}

// whether the line the interpreter has just executed is one stepped over
// on the way to the line a run starts from, its output thrown away
static bool stepping_over(void)
{
    return programStartLine != 0 && emcTaskPlanLevel() == 0
        && (programStartLine < 0 || emcTaskPlanLine() <= programStartLine);
}

// A move canon refused, because a joint would leave its travel along it,
// fails the line like an interpreter error: canon has dropped it and every
// move after it.  On a line stepped over the refusal goes with the rest of
// its output, its moves read from wherever the machine stands.
static int canon_refusal(int retval, bool stepped_over)
{
    char text[LINELEN];

    if (!CANON_MOVE_REFUSED(text, sizeof(text)) || stepped_over) { return retval; }
    emcOperatorError("%s", text);
    return INTERP_ERROR;
}
extern int emcTaskMopup();

void readahead_reading(void)
{
    int readRetval;
    int execRetval;

		if (interp_list.len() <= emc_task_interp_max_len) {
                    int count = 0;
interpret_again:
		    if (emcTaskPlanIsWait()) {
			// delay reading of next line until all is done.
			// Match the stricter check used by mdi_execute_hook:
			// trusting only execState==DONE can race when motion
			// hasn't yet processed a just-issued command (e.g. a
			// G38 probe), letting the next read see a non-empty
			// queue.
			if (interp_list.len() == 0 &&
			    emcTaskCommand == NULL &&
			    emcStatus->task.execState ==
			    EMC_TASK_EXEC::DONE &&
			    emcStatus->motion.traj.queue == 0 &&
			    emcStatus->io.status == RCS_STATUS::DONE) {
			    emcTaskPlanClearWait();
			    goto interpret_again;
			 }
		    } else {
			readRetval = emcTaskPlanRead();
                        readRetval = canon_refusal(readRetval, stepping_over());
			/*! \todo MGS FIXME
			   This if() actually evaluates to if (readRetval != INTERP_OK)...
			   *** Need to look at all calls to things that return INTERP_xxx values! ***
			   MGS */
			if (readRetval > INTERP_MIN_ERROR
				|| readRetval == INTERP_ENDFILE
				|| readRetval == INTERP_EXIT
				|| readRetval == INTERP_EXECUTE_FINISH) {
			    /* emcTaskPlanRead retval != INTERP_OK
			       Signal to the rest of the system that that the interp
			       is now in a paused state. */
			    /*! \todo FIXME The above test *should* be reduced to:
			       readRetVal != INTERP_OK
			       (N.B. Watch for negative error codes.) */
			    emcStatus->task.interpState =
				EMC_TASK_INTERP::WAITING;
			} else {
			    // got a good line
			    // record the line number and command
			    emcStatus->task.readLine = emcTaskPlanLine();

			    emcTaskPlanCommand((char *) &emcStatus->task.
					       command);
			    // and execute it
			    execRetval = emcTaskPlanExecute(NULL);
                            execRetval = canon_refusal(execRetval, stepping_over());
			    // line number may need update after
			    // returns from subprograms in external
			    // files
			    emcStatus->task.readLine = emcTaskPlanLine();
			    if (execRetval > INTERP_MIN_ERROR) {
				emcStatus->task.interpState =
				    EMC_TASK_INTERP::WAITING;
				interp_list.clear();
				emcAbortCleanup(EMC_ABORT::INTERPRETER_ERROR,
						"interpreter error");
			    } else if (execRetval == -1
				    || execRetval == INTERP_EXIT ) {
				emcStatus->task.interpState =
				    EMC_TASK_INTERP::WAITING;
			    } else if (execRetval == INTERP_EXECUTE_FINISH) {
				// INTERP_EXECUTE_FINISH signifies
				// that no more reading should be done until
				// everything
				// outstanding is completed
				emcTaskPlanSetWait();
				// and resynch interp WM
				//emcTaskQueueCommand(&taskPlanSynchCmd);
				emcTaskQueueTaskPlanSynchCmd();
			    } else if (execRetval != 0) {
				// end of file
				emcStatus->task.interpState =
				    EMC_TASK_INTERP::WAITING;
                                emcStatus->task.motionLine = 0;
                                emcStatus->task.readLine = 0;
			    } else {

				// executed a good line
			    }

			    // throw the results away if we're supposed to
			    // read
			    // through it
                            if (stepping_over()) {
				// we're stepping over lines, so check them
				// for
				// limits, etc. and clear then out
				if (0 != checkInterpList(&interp_list,
							 emcStatus)) {
				    // problem with actions, so do same as we
				    // did
				    // for a bad read from emcTaskPlanRead()
				    // above
				    emcStatus->task.interpState =
					EMC_TASK_INTERP::WAITING;
				}
				// and clear it regardless
				interp_list.clear();
			    }

			    if (emcStatus->task.readLine < programStartLine &&
				emcTaskPlanLevel() == 0) {

				//update the position with our current position, as the other positions are only skipped through
				CANON_UPDATE_END_POINT(emcStatus->motion.traj.actualPosition.tran.x,
						       emcStatus->motion.traj.actualPosition.tran.y,
						       emcStatus->motion.traj.actualPosition.tran.z,
						       emcStatus->motion.traj.actualPosition.a,
						       emcStatus->motion.traj.actualPosition.b,
						       emcStatus->motion.traj.actualPosition.c,
						       emcStatus->motion.traj.actualPosition.u,
						       emcStatus->motion.traj.actualPosition.v,
						       emcStatus->motion.traj.actualPosition.w);

				if ((emcStatus->task.readLine + 1 == programStartLine)  &&
				    (emcTaskPlanLevel() == 0))  {

				    emcTaskPlanSynch();

                                    // reset programStartLine so we don't fall into our stepping routines
                                    // if we happen to execute lines before the current point later (due to subroutines).
                                    programStartLine = 0;
                                }
			    }

                            if (count++ < emc_task_interp_max_len
                                    && emcStatus->task.interpState == EMC_TASK_INTERP::READING
                                    && interp_list.len() <= emc_task_interp_max_len * 2/3) {
                                goto interpret_again;
                            }

			}	// else read was OK, so execute
		    }		// else not emcTaskPlanIsWait
		}		// if interp len is less than max
}

static void mdi_execute_abort(void)
{
    int queued_mdi_commands;

    // XXX: Reset needed?
    if (mdi_execute_wait || mdi_execute_next)
        emcTaskPlanReset();
    mdi_execute_level = -1;
    mdi_execute_wait = 0;
    mdi_execute_next = 0;

    queued_mdi_commands = mdi_execute_queue.len();
    if (queued_mdi_commands > 0) {
        log_info("mdi_execute_abort: dropping {} queued MDI commands\n", queued_mdi_commands);
    }
    mdi_execute_queue.clear();
    emcStatus->task.queuedMDIcommands = 0;

    emcStatus->task.interpState = EMC_TASK_INTERP::IDLE;
}

static void mdi_execute_hook(void)
{
    if (mdi_execute_wait && emcTaskPlanIsWait()) {
	// delay reading of next line until all is done
	if (interp_list.len() == 0 &&
	    emcTaskCommand == NULL &&
	    emcStatus->task.execState ==
	    EMC_TASK_EXEC::DONE) {
	    emcTaskPlanClearWait();
	    mdi_execute_wait = 0;
	    mdi_execute_hook();
	}
	return;
    }

    if (
        (mdi_execute_level < 0)
        && (mdi_execute_wait == 0)
        && (mdi_execute_queue.len() > 0)
        && (interp_list.len() == 0)
        && (emcTaskCommand == NULL)
    ) {
	interp_list.append(mdi_execute_queue.get());
        emcStatus->task.queuedMDIcommands = mdi_execute_queue.len();
	return;
    }

    // determine when a MDI command actually finishes normally.
    if (interp_list.len() == 0 &&
	emcTaskCommand == NULL &&
	emcStatus->task.execState ==  EMC_TASK_EXEC::DONE &&
	emcStatus->task.interpState != EMC_TASK_INTERP::IDLE &&
	// not traj.queue: a copy read before the controller ran after
	// the move was sent still shows an empty queue
	emcStatus->motion.status == RCS_STATUS::DONE &&
	emcStatus->io.status == RCS_STATUS::DONE &&
	!mdi_execute_wait &&
	!mdi_execute_next) {

	// finished. Check for dequeuing of queued MDI command is done in emcTaskPlan().
	log_debug(EMC_DEBUG_TASK_ISSUE, "mdi_execute_hook: MDI command '{}' done (remaining: {})\n",
	                               emcStatus->task.command, mdi_input_queue.len());
	emcStatus->task.command[0] = 0;
	emcStatus->task.interpState = EMC_TASK_INTERP::IDLE;
    }

    if (!mdi_execute_next) return;

    if (interp_list.len() > emc_task_interp_max_len) return;

    mdi_execute_next = 0;

    auto msg = std::make_unique<EMC_TASK_PLAN_EXECUTE>();
    msg->command[0] = (char) 0xff;

    interp_list.append(std::move(msg));
}

void readahead_waiting(void)
{
	// now handle call logic
	// check for subsystems done
	if (interp_list.len() == 0 &&
	    emcTaskCommand == NULL &&
	    emcStatus->motion.traj.queue == 0 &&
	    emcStatus->io.status == RCS_STATUS::DONE)
	    // finished
	{
	    int was_open = taskplanopen;
	    if (was_open) {
		emcTaskPlanClose();
		if ((emc_debug & EMC_DEBUG_INTERP) && was_open) {
		    log_info("emcTaskPlanClose() called at {}:{}\n",
		        __FILE__, __LINE__);
		}
		// then resynch interpreter
		emcTaskQueueTaskPlanSynchCmd();
	    } else {
		emcStatus->task.interpState = EMC_TASK_INTERP::IDLE;
	    }
	    emcStatus->task.readLine = 0;
	} else {
	    // still executing
        }
}

static bool allow_while_idle_type() {
    // allow for EMC_TASK_MODE::AUTO, EMC_TASK_MODE::MDI
    // expect immediate command
    RCS_CMD_MSG *emcCommand;
    emcCommand = emcCommandBuffer->get_address();
    switch(emcCommand->_type) {
      case EMC_JOG_CONT_TYPE:
      case EMC_JOG_INCR_TYPE:
      case EMC_JOG_STOP_TYPE:
      case EMC_JOG_ABS_TYPE:
      case EMC_TRAJ_SET_TELEOP_ENABLE_TYPE:
      case EMC_TRAJ_SET_JOG_FRAME_TYPE:
       return 1;
       break;
    }
    return 0;
}

/*
  emcTaskPlan()

  Planner for NC code or manual mode operations
  */
static int emcTaskPlan(void)
{
    NMLTYPE type;
    int retval = 0;

    // check for new command
    if (emcCommand->serial_number != emcStatus->echo_serial_number) {
        // flag it here locally as a new command
	type = emcCommand->_type;
    } else {
	// no new command-- reset local flag
	type = 0;
    }

    // Always display messages
    switch (type) {
    case EMC_OPERATOR_ERROR_TYPE:
    case EMC_OPERATOR_TEXT_TYPE:
    case EMC_OPERATOR_DISPLAY_TYPE:
	retval = emcTaskIssueCommand(emcCommand);
	return retval;
    }

    // handle any new command
    switch (emcStatus->task.state) {
    case EMC_TASK_STATE::OFF:
    case EMC_TASK_STATE::ESTOP:
    case EMC_TASK_STATE::ESTOP_RESET:

	// now switch on the mode
	switch (emcStatus->task.mode) {
	case EMC_TASK_MODE::MANUAL:
	case EMC_TASK_MODE::AUTO:
	case EMC_TASK_MODE::MDI:

	    // now switch on the command
	    switch (type) {
	    case 0:
	    case EMC_NULL_TYPE:
		// no command
		break;

		// immediate commands
	    case EMC_JOINT_SET_BACKLASH_TYPE:
	    case EMC_JOINT_SET_HOMING_PARAMS_TYPE:
	    case EMC_JOINT_SET_FERROR_TYPE:
	    case EMC_JOINT_SET_MIN_FERROR_TYPE:
	    case EMC_JOINT_LOAD_COMP_TYPE:
	    case EMC_JOINT_UNHOME_TYPE:
	    case EMC_TRAJ_SET_SCALE_TYPE:
	    case EMC_TRAJ_SET_RAPID_SCALE_TYPE:
	    case EMC_TRAJ_SET_MAX_VELOCITY_TYPE:
	    case EMC_TRAJ_SET_SPINDLE_SCALE_TYPE:
	    case EMC_TRAJ_SET_FO_ENABLE_TYPE:
	    case EMC_TRAJ_SET_FH_ENABLE_TYPE:
	    case EMC_TRAJ_SET_SO_ENABLE_TYPE:
	    case EMC_TRAJ_SET_VELOCITY_TYPE:
	    case EMC_TRAJ_SET_ACCELERATION_TYPE:
	    case EMC_TASK_SET_MODE_TYPE:
	    case EMC_TASK_SET_STATE_TYPE:
	    case EMC_TASK_PLAN_INIT_TYPE:
	    case EMC_TASK_PLAN_OPEN_TYPE:
	    case EMC_TASK_PLAN_CLOSE_TYPE:
	    case EMC_TASK_PLAN_SET_OPTIONAL_STOP_TYPE:
	    case EMC_TASK_PLAN_SET_BLOCK_DELETE_TYPE:
	    case EMC_TASK_ABORT_TYPE:
	    case EMC_TASK_PLAN_SYNCH_TYPE:
	    case EMC_TRAJ_CLEAR_PROBE_TRIPPED_FLAG_TYPE:
	    case EMC_TRAJ_PROBE_TYPE:
	    case EMC_AUX_INPUT_WAIT_TYPE:
	    case EMC_MOTION_SET_DOUT_TYPE:
	    case EMC_MOTION_ADAPTIVE_TYPE:
	    case EMC_MOTION_SET_AOUT_TYPE:
	    case EMC_TRAJ_RIGID_TAP_TYPE:
	    case EMC_TRAJ_SET_TELEOP_ENABLE_TYPE:
            case EMC_TRAJ_SET_JOG_FRAME_TYPE:
		case EMC_SET_DEBUG_TYPE:
		retval = emcTaskIssueCommand(emcCommand);
		break;

		// one case where we need to be in manual mode
	    case EMC_JOINT_OVERRIDE_LIMITS_TYPE:
		retval = 0;
		if (emcStatus->task.mode == EMC_TASK_MODE::MANUAL) {
		    retval = emcTaskIssueCommand(emcCommand);
		}
		break;

	    case EMC_TOOL_LOAD_TOOL_TABLE_TYPE: {
		// send to IO
		emcTaskQueueCommand(std::make_unique<EMC_TOOL_LOAD_TOOL_TABLE>(*static_cast<EMC_TOOL_LOAD_TOOL_TABLE*>(emcCommand)));
		// signify no more reading
		emcTaskPlanSetWait();
		// then resynch interpreter
		emcTaskQueueTaskPlanSynchCmd();
		break;
	    }
	    case EMC_TOOL_SET_OFFSET_TYPE: {
		// send to IO
		emcTaskQueueCommand(std::make_unique<EMC_TOOL_SET_OFFSET>(*static_cast<EMC_TOOL_SET_OFFSET*>(emcCommand)));
		// signify no more reading
		emcTaskPlanSetWait();
		// then resynch interpreter
		emcTaskQueueTaskPlanSynchCmd();
		break;
	    }

	    case EMC_TOOL_SET_NUMBER_TYPE: {
		// send to IO
		emcTaskQueueCommand(std::make_unique<EMC_TOOL_SET_NUMBER>(*static_cast<EMC_TOOL_SET_NUMBER*>(emcCommand)));
		// signify no more reading
		emcTaskPlanSetWait();
		// then resynch interpreter
		emcTaskQueueTaskPlanSynchCmd();
		break;
	    }

	    default:
		emcOperatorError(_("command (%s) cannot be executed until the machine is out of E-stop and turned on"), emc_symbol_lookup(type));
		retval = -1;
		break;

	    }			// switch (type)

	default:
	    // invalid mode
	    break;

	}			// switch (mode)

	break;			// case EMC_TASK_STATE::OFF,ESTOP,ESTOP_RESET

    case EMC_TASK_STATE::ON:
	/* we can do everything (almost) when the machine is on, so let's
	   switch on the execution mode */
	switch (emcStatus->task.mode) {
	case EMC_TASK_MODE::MANUAL:	// ON, MANUAL
	    switch (type) {
	    case 0:
	    case EMC_NULL_TYPE:
		// no command
		break;

		// immediate commands

	    case EMC_JOINT_SET_BACKLASH_TYPE:
	    case EMC_JOINT_SET_HOMING_PARAMS_TYPE:
	    case EMC_JOINT_SET_FERROR_TYPE:
	    case EMC_JOINT_SET_MIN_FERROR_TYPE:
	    case EMC_JOINT_SET_MAX_POSITION_LIMIT_TYPE:
	    case EMC_JOINT_SET_MIN_POSITION_LIMIT_TYPE:
	    case EMC_JOINT_HALT_TYPE:
	    case EMC_JOINT_HOME_TYPE:
	    case EMC_JOINT_UNHOME_TYPE:
	    case EMC_JOG_CONT_TYPE:
	    case EMC_JOG_INCR_TYPE:
	    case EMC_JOG_ABS_TYPE:
	    case EMC_JOG_STOP_TYPE:
	    case EMC_JOINT_OVERRIDE_LIMITS_TYPE:
	    case EMC_TRAJ_SET_SCALE_TYPE:
	    case EMC_TRAJ_SET_RAPID_SCALE_TYPE:
	    case EMC_TRAJ_SET_MAX_VELOCITY_TYPE:
	    case EMC_TRAJ_SET_SPINDLE_SCALE_TYPE:
	    case EMC_TRAJ_SET_FO_ENABLE_TYPE:
	    case EMC_TRAJ_SET_FH_ENABLE_TYPE:
	    case EMC_TRAJ_SET_SO_ENABLE_TYPE:
	    case EMC_SPINDLE_SPEED_TYPE:
	    case EMC_SPINDLE_ON_TYPE:
	    case EMC_SPINDLE_OFF_TYPE:
	    case EMC_SPINDLE_BRAKE_RELEASE_TYPE:
	    case EMC_SPINDLE_BRAKE_ENGAGE_TYPE:
	    case EMC_SPINDLE_INCREASE_TYPE:
	    case EMC_SPINDLE_DECREASE_TYPE:
	    case EMC_SPINDLE_CONSTANT_TYPE:
	    case EMC_COOLANT_MIST_ON_TYPE:
	    case EMC_COOLANT_MIST_OFF_TYPE:
	    case EMC_COOLANT_FLOOD_ON_TYPE:
	    case EMC_COOLANT_FLOOD_OFF_TYPE:
	    case EMC_TASK_SET_MODE_TYPE:
	    case EMC_TASK_SET_STATE_TYPE:
	    case EMC_TASK_ABORT_TYPE:
	    case EMC_TASK_PLAN_OPEN_TYPE:
	    case EMC_TASK_PLAN_CLOSE_TYPE:
	    case EMC_TASK_PLAN_PAUSE_TYPE:
		case EMC_TASK_PLAN_REVERSE_TYPE:
		case EMC_TASK_PLAN_FORWARD_TYPE:
	    case EMC_TASK_PLAN_RESUME_TYPE:
	    case EMC_TASK_PLAN_INIT_TYPE:
	    case EMC_TASK_PLAN_SYNCH_TYPE:
	    case EMC_TASK_PLAN_SET_OPTIONAL_STOP_TYPE:
	    case EMC_TASK_PLAN_SET_BLOCK_DELETE_TYPE:
	    case EMC_TASK_PLAN_OPTIONAL_STOP_TYPE:
	    case EMC_TRAJ_CLEAR_PROBE_TRIPPED_FLAG_TYPE:
	    case EMC_TRAJ_PROBE_TYPE:
	    case EMC_AUX_INPUT_WAIT_TYPE:
	    case EMC_MOTION_SET_DOUT_TYPE:
	    case EMC_MOTION_SET_AOUT_TYPE:
	    case EMC_MOTION_ADAPTIVE_TYPE:
	    case EMC_TRAJ_RIGID_TAP_TYPE:
	    case EMC_TRAJ_SET_TELEOP_ENABLE_TYPE:
            case EMC_TRAJ_SET_JOG_FRAME_TYPE:
		case EMC_SET_DEBUG_TYPE:
		retval = emcTaskIssueCommand(emcCommand);
		break;

		// queued commands

	    case EMC_TASK_PLAN_EXECUTE_TYPE:
		// resynch the interpreter, since we may have moved
		// externally
		emcTaskQueueTaskPlanSynchCmd();
		// and now call for interpreter execute
		retval = emcTaskIssueCommand(emcCommand);
		break;

	    case EMC_TOOL_LOAD_TOOL_TABLE_TYPE: {
		// send to IO
		emcTaskQueueCommand(std::make_unique<EMC_TOOL_LOAD_TOOL_TABLE>(*static_cast<EMC_TOOL_LOAD_TOOL_TABLE*>(emcCommand)));
		// signify no more reading
		emcTaskPlanSetWait();
		// then resynch interpreter
		emcTaskQueueTaskPlanSynchCmd();
		break;
	    }
	    case EMC_TOOL_SET_OFFSET_TYPE: {
		// send to IO
		emcTaskQueueCommand(std::make_unique<EMC_TOOL_SET_OFFSET>(*static_cast<EMC_TOOL_SET_OFFSET*>(emcCommand)));
		// signify no more reading
		emcTaskPlanSetWait();
		// then resynch interpreter
		emcTaskQueueTaskPlanSynchCmd();
		break;
	    }

	    case EMC_TOOL_SET_NUMBER_TYPE: {
		// send to IO
		emcTaskQueueCommand(std::make_unique<EMC_TOOL_SET_NUMBER>(*static_cast<EMC_TOOL_SET_NUMBER*>(emcCommand)));
		// signify no more reading
		emcTaskPlanSetWait();
		// then resynch interpreter
		emcTaskQueueTaskPlanSynchCmd();
		break;
	    }

	    case EMC_TASK_PLAN_RUN_TYPE:
                if (GET_EXTERNAL_OFFSET_APPLIED()) {
                    // err here, fewer err reports
		    retval = -1;
		}
		break;

		// otherwise we can't handle it
	    default:
		emcOperatorError(_("can't do that (%s:%d) in manual mode"), emc_symbol_lookup(type),(int) type);
		retval = -1;
		break;

	    }			// switch (type) in ON, MANUAL

	    break;		// case EMC_TASK_MODE::MANUAL

	case EMC_TASK_MODE::AUTO:	// ON, AUTO
	    switch (emcStatus->task.interpState) {
	    case EMC_TASK_INTERP::IDLE:	// ON, AUTO, IDLE
		switch (type) {
		case 0:
		case EMC_NULL_TYPE:
		    // no command
		    break;

		    // immediate commands

		case EMC_JOINT_SET_BACKLASH_TYPE:
		case EMC_JOINT_SET_HOMING_PARAMS_TYPE:
		case EMC_JOINT_SET_FERROR_TYPE:
		case EMC_JOINT_SET_MIN_FERROR_TYPE:
		case EMC_JOINT_UNHOME_TYPE:
		case EMC_TRAJ_SET_SCALE_TYPE:
		case EMC_TRAJ_SET_RAPID_SCALE_TYPE:
		case EMC_TRAJ_SET_MAX_VELOCITY_TYPE:
		case EMC_TRAJ_SET_SPINDLE_SCALE_TYPE:
		case EMC_TRAJ_SET_FO_ENABLE_TYPE:
        	case EMC_TRAJ_SET_FH_ENABLE_TYPE:
		case EMC_TRAJ_SET_SO_ENABLE_TYPE:
		case EMC_SPINDLE_SPEED_TYPE:
		case EMC_SPINDLE_ORIENT_TYPE:
		case EMC_SPINDLE_WAIT_ORIENT_COMPLETE_TYPE:
		case EMC_SPINDLE_ON_TYPE:
		case EMC_SPINDLE_OFF_TYPE:
		case EMC_SPINDLE_BRAKE_RELEASE_TYPE:
		case EMC_SPINDLE_BRAKE_ENGAGE_TYPE:
		case EMC_SPINDLE_INCREASE_TYPE:
		case EMC_SPINDLE_DECREASE_TYPE:
		case EMC_SPINDLE_CONSTANT_TYPE:
		case EMC_COOLANT_MIST_ON_TYPE:
		case EMC_COOLANT_MIST_OFF_TYPE:
		case EMC_COOLANT_FLOOD_ON_TYPE:
		case EMC_COOLANT_FLOOD_OFF_TYPE:
		case EMC_TASK_SET_MODE_TYPE:
		case EMC_TASK_SET_STATE_TYPE:
		case EMC_TASK_ABORT_TYPE:
		case EMC_TASK_PLAN_INIT_TYPE:
		case EMC_TASK_PLAN_OPEN_TYPE:
                case EMC_TASK_PLAN_CLOSE_TYPE:
		case EMC_TASK_PLAN_RUN_TYPE:
		case EMC_TASK_PLAN_EXECUTE_TYPE:
		case EMC_TASK_PLAN_PAUSE_TYPE:
		case EMC_TASK_PLAN_REVERSE_TYPE:
		case EMC_TASK_PLAN_FORWARD_TYPE:
		case EMC_TASK_PLAN_RESUME_TYPE:
		case EMC_TASK_PLAN_SET_OPTIONAL_STOP_TYPE:
		case EMC_TASK_PLAN_SET_BLOCK_DELETE_TYPE:
		case EMC_TASK_PLAN_OPTIONAL_STOP_TYPE:
		case EMC_TRAJ_CLEAR_PROBE_TRIPPED_FLAG_TYPE:
		case EMC_TRAJ_PROBE_TYPE:
		case EMC_AUX_INPUT_WAIT_TYPE:
		case EMC_TRAJ_RIGID_TAP_TYPE:
		case EMC_SET_DEBUG_TYPE:
		    retval = emcTaskIssueCommand(emcCommand);
		    break;

		case EMC_TASK_PLAN_STEP_TYPE:
		    // handles case where first action is to step the program
		    taskPlanRunCmd.line = 0;	// run from start
		    /*! \todo FIXME-- can have GUI set this; send a run instead of a
		       step */
		    retval = emcTaskIssueCommand(&taskPlanRunCmd);
		    if(retval != 0) break;
		    emcTrajPause();
		    if (emcStatus->task.interpState != EMC_TASK_INTERP::PAUSED) {
			interpResumeState = emcStatus->task.interpState;
		    }
		    emcStatus->task.interpState = EMC_TASK_INTERP::PAUSED;
		    emcStatus->task.task_paused = 1;
		    retval = 0;
		    break;

		case EMC_TOOL_LOAD_TOOL_TABLE_TYPE: {
		    // send to IO
		    emcTaskQueueCommand(std::make_unique<EMC_TOOL_LOAD_TOOL_TABLE>(*static_cast<EMC_TOOL_LOAD_TOOL_TABLE*>(emcCommand)));
		    // signify no more reading
		    emcTaskPlanSetWait();
		    // then resynch interpreter
		    emcTaskQueueTaskPlanSynchCmd();
		    break;
	        }
	    	case EMC_TOOL_SET_OFFSET_TYPE: {
		    // send to IO
		    emcTaskQueueCommand(std::make_unique<EMC_TOOL_SET_OFFSET>(*static_cast<EMC_TOOL_SET_OFFSET*>(emcCommand)));
		    // signify no more reading
		    emcTaskPlanSetWait();
		    // then resynch interpreter
		    emcTaskQueueTaskPlanSynchCmd();
		    break;
	        }

		// otherwise we can't handle it
	    	default:
		    //EMC_TASK_MODE::AUTO(2) && EMC_TASK_INTERP::IDLE(1)
        	    if ( allow_while_idle_type() ) {
                        retval = emcTaskIssueCommand(emcCommand);
		        break;
                    }
		    emcOperatorError(_("can't do that (%s) in auto mode with the interpreter idle"), emc_symbol_lookup(type));
		    retval = -1;
		    break;

		}		// switch (type) in ON, AUTO, IDLE

	        break;		// EMC_TASK_INTERP::IDLE

	    case EMC_TASK_INTERP::READING:	// ON, AUTO, READING
		switch (type) {
		case 0:
		case EMC_NULL_TYPE:
		    // no command
		    break;

		    // immediate commands

		case EMC_JOINT_SET_BACKLASH_TYPE:
		case EMC_JOINT_SET_HOMING_PARAMS_TYPE:
		case EMC_JOINT_SET_FERROR_TYPE:
		case EMC_JOINT_SET_MIN_FERROR_TYPE:
		case EMC_JOINT_UNHOME_TYPE:
		case EMC_TRAJ_SET_SCALE_TYPE:
		case EMC_TRAJ_SET_RAPID_SCALE_TYPE:
                case EMC_TRAJ_SET_MAX_VELOCITY_TYPE:
		case EMC_TRAJ_SET_SPINDLE_SCALE_TYPE:
		case EMC_TRAJ_SET_FO_ENABLE_TYPE:
		case EMC_TRAJ_SET_FH_ENABLE_TYPE:
		case EMC_TRAJ_SET_SO_ENABLE_TYPE:
		case EMC_SPINDLE_INCREASE_TYPE:
		case EMC_SPINDLE_DECREASE_TYPE:
		case EMC_SPINDLE_CONSTANT_TYPE:
		case EMC_TASK_PLAN_PAUSE_TYPE:
		case EMC_TASK_PLAN_REVERSE_TYPE:
		case EMC_TASK_PLAN_FORWARD_TYPE:
		case EMC_TASK_PLAN_RESUME_TYPE:
		case EMC_TASK_PLAN_SET_OPTIONAL_STOP_TYPE:
		case EMC_TASK_PLAN_SET_BLOCK_DELETE_TYPE:
		case EMC_TASK_PLAN_OPTIONAL_STOP_TYPE:
		case EMC_TASK_SET_MODE_TYPE:
		case EMC_TASK_SET_STATE_TYPE:
		case EMC_TASK_ABORT_TYPE:
		case EMC_TRAJ_CLEAR_PROBE_TRIPPED_FLAG_TYPE:
		case EMC_TRAJ_PROBE_TYPE:
		case EMC_AUX_INPUT_WAIT_TYPE:
		case EMC_TRAJ_RIGID_TAP_TYPE:
		case EMC_SET_DEBUG_TYPE:
                case EMC_COOLANT_MIST_ON_TYPE:
                case EMC_COOLANT_MIST_OFF_TYPE:
                case EMC_COOLANT_FLOOD_ON_TYPE:
                case EMC_COOLANT_FLOOD_OFF_TYPE:
		    retval = emcTaskIssueCommand(emcCommand);
		    return retval;
		    break;

		case EMC_TASK_PLAN_STEP_TYPE:
		    emcStatus->motion.traj.single_stepping = 1;
		    stepping = 1;	// set stepping mode in case it's not
		    steppingWait = 0;	// clear the wait
		    break;

		    // otherwise we can't handle it
		default:
		    emcOperatorError(_("can't do that (%s) in auto mode with the interpreter reading"), emc_symbol_lookup(type));
		    retval = -1;
		    break;

		}		// switch (type) in ON, AUTO, READING

               // handle interp readahead logic
                readahead_reading();

		break;		// EMC_TASK_INTERP::READING

	    case EMC_TASK_INTERP::PAUSED:	// ON, AUTO, PAUSED
		switch (type) {
		case 0:
		case EMC_NULL_TYPE:
		    // no command
		    break;

		    // immediate commands

		case EMC_JOINT_SET_BACKLASH_TYPE:
		case EMC_JOINT_SET_HOMING_PARAMS_TYPE:
		case EMC_JOINT_SET_FERROR_TYPE:
		case EMC_JOINT_SET_MIN_FERROR_TYPE:
		case EMC_JOINT_UNHOME_TYPE:
		case EMC_TRAJ_SET_SCALE_TYPE:
		case EMC_TRAJ_SET_RAPID_SCALE_TYPE:
		case EMC_TRAJ_SET_MAX_VELOCITY_TYPE:
		case EMC_TRAJ_SET_SPINDLE_SCALE_TYPE:
		case EMC_TRAJ_SET_FO_ENABLE_TYPE:
	        case EMC_TRAJ_SET_FH_ENABLE_TYPE:
		case EMC_TRAJ_SET_SO_ENABLE_TYPE:
		case EMC_SPINDLE_SPEED_TYPE:
		case EMC_SPINDLE_ORIENT_TYPE:
		case EMC_SPINDLE_WAIT_ORIENT_COMPLETE_TYPE:
		case EMC_SPINDLE_ON_TYPE:
		case EMC_SPINDLE_OFF_TYPE:
		case EMC_SPINDLE_BRAKE_RELEASE_TYPE:
		case EMC_SPINDLE_BRAKE_ENGAGE_TYPE:
		case EMC_SPINDLE_INCREASE_TYPE:
		case EMC_SPINDLE_DECREASE_TYPE:
		case EMC_SPINDLE_CONSTANT_TYPE:
		case EMC_COOLANT_MIST_ON_TYPE:
		case EMC_COOLANT_MIST_OFF_TYPE:
		case EMC_COOLANT_FLOOD_ON_TYPE:
		case EMC_COOLANT_FLOOD_OFF_TYPE:
		case EMC_TASK_SET_MODE_TYPE:
		case EMC_TASK_SET_STATE_TYPE:
		case EMC_TASK_ABORT_TYPE:
		case EMC_TASK_PLAN_EXECUTE_TYPE:
		case EMC_TASK_PLAN_PAUSE_TYPE:
		case EMC_TASK_PLAN_REVERSE_TYPE:
		case EMC_TASK_PLAN_FORWARD_TYPE:
		case EMC_TASK_PLAN_RESUME_TYPE:
		case EMC_TASK_PLAN_SET_OPTIONAL_STOP_TYPE:
		case EMC_TASK_PLAN_SET_BLOCK_DELETE_TYPE:
		case EMC_TASK_PLAN_OPTIONAL_STOP_TYPE:
		case EMC_TRAJ_CLEAR_PROBE_TRIPPED_FLAG_TYPE:
		case EMC_TRAJ_PROBE_TYPE:
		case EMC_AUX_INPUT_WAIT_TYPE:
		case EMC_TRAJ_RIGID_TAP_TYPE:
		case EMC_SET_DEBUG_TYPE:
		    retval = emcTaskIssueCommand(emcCommand);
		    break;

		case EMC_TASK_PLAN_STEP_TYPE:
		    emcStatus->motion.traj.single_stepping = 1;
		    stepping = 1;
		    steppingWait = 0;
		    if (emcStatus->motion.traj.paused &&
			emcStatus->motion.traj.queue > 0) {
			// there are pending motions paused; step them
			emcTrajStep();
		    } else {
			emcStatus->task.interpState = interpResumeState;
		    }
		    emcStatus->task.task_paused = 1;
		    break;

		    // otherwise we can't handle it
		default:
		    emcOperatorError(_("can't do that (%s) in auto mode with the interpreter paused"), emc_symbol_lookup(type));
		    retval = -1;
		    break;

		}		// switch (type) in ON, AUTO, PAUSED

		break;		// EMC_TASK_INTERP::PAUSED

	    case EMC_TASK_INTERP::WAITING:
		// interpreter ran to end
		// handle input commands
		switch (type) {
		case 0:
		case EMC_NULL_TYPE:
		    // no command
		    break;

		    // immediate commands

		case EMC_JOINT_SET_BACKLASH_TYPE:
		case EMC_JOINT_SET_HOMING_PARAMS_TYPE:
		case EMC_JOINT_SET_FERROR_TYPE:
		case EMC_JOINT_SET_MIN_FERROR_TYPE:
		case EMC_JOINT_UNHOME_TYPE:
		case EMC_TRAJ_SET_SCALE_TYPE:
		case EMC_TRAJ_SET_RAPID_SCALE_TYPE:
		case EMC_TRAJ_SET_MAX_VELOCITY_TYPE:
		case EMC_TRAJ_SET_SPINDLE_SCALE_TYPE:
		case EMC_TRAJ_SET_FO_ENABLE_TYPE:
	        case EMC_TRAJ_SET_FH_ENABLE_TYPE:
		case EMC_TRAJ_SET_SO_ENABLE_TYPE:
		case EMC_SPINDLE_INCREASE_TYPE:
		case EMC_SPINDLE_DECREASE_TYPE:
		case EMC_SPINDLE_CONSTANT_TYPE:
		case EMC_TASK_PLAN_EXECUTE_TYPE:
		case EMC_TASK_PLAN_PAUSE_TYPE:
		case EMC_TASK_PLAN_REVERSE_TYPE:
		case EMC_TASK_PLAN_FORWARD_TYPE:
		case EMC_TASK_PLAN_RESUME_TYPE:
		case EMC_TASK_PLAN_SET_OPTIONAL_STOP_TYPE:
		case EMC_TASK_PLAN_SET_BLOCK_DELETE_TYPE:
		case EMC_TASK_PLAN_OPTIONAL_STOP_TYPE:
		case EMC_TASK_SET_MODE_TYPE:
		case EMC_TASK_SET_STATE_TYPE:
		case EMC_TASK_ABORT_TYPE:
		case EMC_TRAJ_CLEAR_PROBE_TRIPPED_FLAG_TYPE:
		case EMC_TRAJ_PROBE_TYPE:
		case EMC_AUX_INPUT_WAIT_TYPE:
	        case EMC_TRAJ_RIGID_TAP_TYPE:
		case EMC_SET_DEBUG_TYPE:
                case EMC_COOLANT_MIST_ON_TYPE:
                case EMC_COOLANT_MIST_OFF_TYPE:
                case EMC_COOLANT_FLOOD_ON_TYPE:
                case EMC_COOLANT_FLOOD_OFF_TYPE:
		    retval = emcTaskIssueCommand(emcCommand);
		    break;

		case EMC_TASK_PLAN_STEP_TYPE:
		    emcStatus->motion.traj.single_stepping = 1;
		    stepping = 1;	// set stepping mode in case it's not
		    steppingWait = 0;	// clear the wait
		    break;

		    // otherwise we can't handle it
		default:
		    emcOperatorError(_("can't do that (%s) in auto mode with the interpreter waiting"), emc_symbol_lookup(type));
		    retval = -1;
		    break;

		}		// switch (type) in ON, AUTO, WAITING

                // handle interp readahead logic
                readahead_waiting();

		break;		// end of case EMC_TASK_INTERP::WAITING

	    default:
		// coding error
		log_error("invalid mode({})", (int)emcStatus->task.mode);
		retval = -1;
		break;

	    }			// switch (mode) in ON, AUTO

	    break;		// case EMC_TASK_MODE::AUTO

	case EMC_TASK_MODE::MDI:	// ON, MDI
	    switch (type) {
	    case 0:
	    case EMC_NULL_TYPE:
		// no command
		break;

		// immediate commands

	    case EMC_JOINT_SET_BACKLASH_TYPE:
	    case EMC_JOINT_SET_HOMING_PARAMS_TYPE:
	    case EMC_JOINT_SET_FERROR_TYPE:
	    case EMC_JOINT_SET_MIN_FERROR_TYPE:
	    case EMC_JOINT_UNHOME_TYPE:
	    case EMC_TRAJ_SET_SCALE_TYPE:
	    case EMC_TRAJ_SET_RAPID_SCALE_TYPE:
	    case EMC_TRAJ_SET_MAX_VELOCITY_TYPE:
	    case EMC_TRAJ_SET_SPINDLE_SCALE_TYPE:
	    case EMC_TRAJ_SET_FO_ENABLE_TYPE:
	    case EMC_TRAJ_SET_FH_ENABLE_TYPE:
	    case EMC_TRAJ_SET_SO_ENABLE_TYPE:
	    case EMC_SPINDLE_SPEED_TYPE:
	    case EMC_SPINDLE_ORIENT_TYPE:
	    case EMC_SPINDLE_WAIT_ORIENT_COMPLETE_TYPE:
	    case EMC_SPINDLE_ON_TYPE:
	    case EMC_SPINDLE_OFF_TYPE:
	    case EMC_SPINDLE_BRAKE_RELEASE_TYPE:
	    case EMC_SPINDLE_BRAKE_ENGAGE_TYPE:
	    case EMC_SPINDLE_INCREASE_TYPE:
	    case EMC_SPINDLE_DECREASE_TYPE:
	    case EMC_SPINDLE_CONSTANT_TYPE:
	    case EMC_COOLANT_MIST_ON_TYPE:
	    case EMC_COOLANT_MIST_OFF_TYPE:
	    case EMC_COOLANT_FLOOD_ON_TYPE:
	    case EMC_COOLANT_FLOOD_OFF_TYPE:
	    case EMC_TASK_SET_MODE_TYPE:
	    case EMC_TASK_SET_STATE_TYPE:
	    case EMC_TASK_PLAN_INIT_TYPE:
	    case EMC_TASK_PLAN_OPEN_TYPE:
	    case EMC_TASK_PLAN_CLOSE_TYPE:
	    case EMC_TASK_PLAN_PAUSE_TYPE:
	    case EMC_TASK_PLAN_REVERSE_TYPE:
	    case EMC_TASK_PLAN_FORWARD_TYPE:
	    case EMC_TASK_PLAN_SET_OPTIONAL_STOP_TYPE:
	    case EMC_TASK_PLAN_SET_BLOCK_DELETE_TYPE:
	    case EMC_TASK_PLAN_RESUME_TYPE:
	    case EMC_TASK_PLAN_OPTIONAL_STOP_TYPE:
	    case EMC_TASK_PLAN_SYNCH_TYPE:
	    case EMC_TASK_ABORT_TYPE:
	    case EMC_TRAJ_CLEAR_PROBE_TRIPPED_FLAG_TYPE:
	    case EMC_TRAJ_PROBE_TYPE:
	    case EMC_AUX_INPUT_WAIT_TYPE:
	    case EMC_MOTION_SET_DOUT_TYPE:
	    case EMC_MOTION_SET_AOUT_TYPE:
	    case EMC_MOTION_ADAPTIVE_TYPE:
	    case EMC_TRAJ_RIGID_TAP_TYPE:
	    case EMC_SET_DEBUG_TYPE:
		retval = emcTaskIssueCommand(emcCommand);
		break;

	    case EMC_TASK_PLAN_EXECUTE_TYPE:
                // If there are no queued MDI commands, no commands in
                // interp_list, and waitFlag isn't set, then this new
                // incoming MDI command can just be issued directly.
                // Otherwise we need to queue it and deal with it
                // later.  A kinematics switch task still waits on ends
                // in a resynch: a line read before it is read under the
                // old kinematics.  The switch of an abort routine sets
                // no waitFlag, so ask for it here.
                if (
                    (mdi_execute_queue.len() == 0)
                    && (interp_list.len() == 0)
                    && (emcTaskCommand == NULL)
                    && (emcTaskPlanIsWait() == 0)
                    && (emcStatus->task.execState != EMC_TASK_EXEC::WAITING_FOR_KINS_SWITCH)
                ) {
                    retval = emcTaskIssueCommand(emcCommand);
                } else {
		    auto cmd = std::make_unique<EMC_TASK_PLAN_EXECUTE>();
		    rtapi_strlcpy(cmd->command, static_cast<EMC_TASK_PLAN_EXECUTE*>(emcCommand)->command, sizeof(cmd->command));
                    mdi_execute_queue.append(std::move(cmd));
                    emcStatus->task.queuedMDIcommands = mdi_execute_queue.len();
                    // not idle while an MDI waits its turn: the status
                    // that echoes it must not read as done
                    emcStatus->task.interpState = EMC_TASK_INTERP::READING;
                    retval = 0;
                }
                break;

	    case EMC_TOOL_LOAD_TOOL_TABLE_TYPE: {
		// send to IO
		emcTaskQueueCommand(std::make_unique<EMC_TOOL_LOAD_TOOL_TABLE>(*static_cast<EMC_TOOL_LOAD_TOOL_TABLE*>(emcCommand)));
		// signify no more reading
		emcTaskPlanSetWait();
		// then resynch interpreter
		emcTaskQueueTaskPlanSynchCmd();
		break;
	    }
	    case EMC_TOOL_SET_OFFSET_TYPE: {
		// send to IO
		emcTaskQueueCommand(std::make_unique<EMC_TOOL_SET_OFFSET>(*static_cast<EMC_TOOL_SET_OFFSET*>(emcCommand)));
		// signify no more reading
		emcTaskPlanSetWait();
		// then resynch interpreter
		emcTaskQueueTaskPlanSynchCmd();
		break;
	    }

		// otherwise we can't handle it
	    default:
	        //EMC_TASK_MODE::MDI(3) && EMC_TASK_INTERP::IDLE(1)
                if ( allow_while_idle_type() ) {
                    retval = emcTaskIssueCommand(emcCommand);
		    break;
                }
		emcOperatorError(_("can't do that (%s:%d) in MDI mode"), emc_symbol_lookup(type),(int) type);

		retval = -1;
		break;

	    }			// switch (type) in ON, MDI
	    mdi_execute_hook();

	    break;		// case EMC_TASK_MODE::MDI

	default:
	    break;

	}			// switch (mode)

	break;			// case EMC_TASK_STATE::ON

    default:
	break;

    }				// switch (task.state)

    return retval;
}

/*
   emcTaskCheckPreconditions() is called for commands on the interp_list.
   Immediate commands, i.e., commands sent from calls to emcTaskIssueCommand()
   in emcTaskPlan() directly, are not handled here.

   The return value is a state for emcTaskExecute() to wait on, e.g.,
   EMC_TASK_EXEC::WAITING_FOR_MOTION, before the command can be sent out.
   */
static EMC_TASK_EXEC emcTaskCheckPreconditions(NMLmsg * cmd)
{
    if (NULL == cmd) {
	return EMC_TASK_EXEC::DONE;
    }

    switch (cmd->_type) {
	// operator messages, if queued, will go out when everything before
	// them is done
    case EMC_OPERATOR_ERROR_TYPE:
    case EMC_OPERATOR_TEXT_TYPE:
    case EMC_OPERATOR_DISPLAY_TYPE:
    case EMC_SYSTEM_CMD_TYPE:
    case EMC_TRAJ_PROBE_TYPE:	// prevent blending of this
    case EMC_TRAJ_RIGID_TAP_TYPE: //and this
    case EMC_TRAJ_CLEAR_PROBE_TRIPPED_FLAG_TYPE:	// and this
    case EMC_AUX_INPUT_WAIT_TYPE:
    case EMC_SPINDLE_WAIT_ORIENT_COMPLETE_TYPE:
	return EMC_TASK_EXEC::WAITING_FOR_MOTION_AND_IO;
	break;

    case EMC_TRAJ_LINEAR_MOVE_TYPE:
    case EMC_TRAJ_JOINT_MOVE_TYPE:
    case EMC_TRAJ_CIRCULAR_MOVE_TYPE:
    case EMC_TRAJ_SET_VELOCITY_TYPE:
    case EMC_TRAJ_SET_ACCELERATION_TYPE:
    case EMC_TRAJ_SET_TERM_COND_TYPE:
    case EMC_TRAJ_SET_SPINDLESYNC_TYPE:
    case EMC_TRAJ_SET_FO_ENABLE_TYPE:
    case EMC_TRAJ_SET_FH_ENABLE_TYPE:
    case EMC_TRAJ_SET_SO_ENABLE_TYPE:
	return EMC_TASK_EXEC::WAITING_FOR_IO;
	break;

    case EMC_TRAJ_SET_OFFSET_TYPE:
	// this applies the tool length offset variable after previous
	// motions
    case EMC_TRAJ_SET_G5X_TYPE:
    case EMC_TRAJ_SET_G92_TYPE:
    case EMC_TRAJ_SET_ROTATION_TYPE:
    case EMC_TRAJ_SET_G68_TYPE:
	// this applies the program origin after previous motions
	return EMC_TASK_EXEC::WAITING_FOR_MOTION;
	break;

    case EMC_TOOL_LOAD_TYPE:
    case EMC_COOLANT_MIST_ON_TYPE:
    case EMC_COOLANT_MIST_OFF_TYPE:
    case EMC_COOLANT_FLOOD_ON_TYPE:
    case EMC_COOLANT_FLOOD_OFF_TYPE:
    case EMC_SPINDLE_SPEED_TYPE:
    case EMC_SPINDLE_ON_TYPE:
    case EMC_SPINDLE_OFF_TYPE:
    case EMC_SPINDLE_ORIENT_TYPE: // not sure
	return EMC_TASK_EXEC::WAITING_FOR_MOTION_AND_IO;
	break;

    case EMC_TOOL_PREPARE_TYPE:
	return EMC_TASK_EXEC::WAITING_FOR_IO;
	break;

    case EMC_TOOL_LOAD_TOOL_TABLE_TYPE:
    case EMC_TOOL_SET_OFFSET_TYPE:
	return EMC_TASK_EXEC::WAITING_FOR_MOTION_AND_IO;
	break;

    case EMC_TOOL_SET_NUMBER_TYPE:
	return EMC_TASK_EXEC::WAITING_FOR_IO;
	break;

    case EMC_TASK_PLAN_PAUSE_TYPE:
    case EMC_TASK_PLAN_OPTIONAL_STOP_TYPE:
	/* pause on the interp list is queued, so wait until all are done */
	return EMC_TASK_EXEC::WAITING_FOR_MOTION_AND_IO;
	break;

    case EMC_TASK_PLAN_END_TYPE:
	return EMC_TASK_EXEC::WAITING_FOR_MOTION_AND_IO;
	break;

    case EMC_TASK_PLAN_INIT_TYPE:
    case EMC_TASK_PLAN_RUN_TYPE:
    case EMC_TASK_PLAN_SYNCH_TYPE:
    case EMC_TASK_PLAN_EXECUTE_TYPE:
	return EMC_TASK_EXEC::WAITING_FOR_MOTION_AND_IO;
	break;

    case EMC_TRAJ_DELAY_TYPE:
	return EMC_TASK_EXEC::WAITING_FOR_MOTION_AND_IO;
	break;

    case EMC_MOTION_SET_AOUT_TYPE:
	if ((reinterpret_cast<EMC_MOTION_SET_AOUT *>(cmd))->now) {
    	    return EMC_TASK_EXEC::WAITING_FOR_MOTION;
	}
	return EMC_TASK_EXEC::DONE;
	break;

    case EMC_MOTION_SET_DOUT_TYPE:
	if ((reinterpret_cast<EMC_MOTION_SET_DOUT *>(cmd))->now) {
    	    return EMC_TASK_EXEC::WAITING_FOR_MOTION;
	}
	return EMC_TASK_EXEC::DONE;
	break;

    case EMC_MOTION_ADAPTIVE_TYPE:
	return EMC_TASK_EXEC::WAITING_FOR_MOTION;
	break;

    case EMC_TRAJ_SELECT_KINS_TYPE:
	return EMC_TASK_EXEC::WAITING_FOR_MOTION_AND_IO;
	break;

    case EMC_JOINT_HOME_TYPE:        // G28.2: program-order homing
	// drain prior motion before homing; without this case a queued home
	// hit default -> EMC_TASK_EXEC::ERROR and was silently dropped
	// (never reached motion).
	return EMC_TASK_EXEC::WAITING_FOR_MOTION;

    default:
	// unrecognized command
	if (emc_debug & EMC_DEBUG_TASK_ISSUE) {
	    log_error("preconditions: unrecognized command {}:{}\n",
	            (int)cmd->_type, emc_symbol_lookup(cmd->_type));
	}
	return EMC_TASK_EXEC::ERROR;
	break;
    }

    return EMC_TASK_EXEC::DONE;
}

// puts command on interp list
int emcTaskQueueCommand(std::unique_ptr<NMLmsg> &&cmd)
{
    if (nullptr == cmd) {
	return 0;
    }
    interp_list.append(std::move(cmd));

    return 0;
}

// The tilted work plane's axes in world coordinates, for motion to jog
// along: the plane's rotation turned by the rotation of the coordinate
// system it was defined in, Rz(xy) * Ry(zx) * Rx(yz) as canon applies it,
// and then by the second feature coordinate system where the plane is cut
// through one.  Motion hears only of a change, so a program without a
// plane sends it nothing
static int sendWorkPlane()
{
    static double sent[9];
    static int sent_active = 0;
    const double *g = emcStatus->task.g68_rotation;
    const double *k = emcStatus->task.g68_kins_rotation;
    double q[9], r[9], m[9];
    int active = emcStatus->task.g68_active, retval;
    double a = emcStatus->task.rotation_yz * M_PI / 180.0, b = emcStatus->task.rotation_zx * M_PI / 180.0;
    double c = emcStatus->task.rotation_xy * M_PI / 180.0;
    double ca = cos(a), sa = sin(a), cb = cos(b), sb = sin(b), cc = cos(c), sc = sin(c);

    m[0] = cc*cb; m[1] = cc*sb*sa - sc*ca; m[2] = cc*sb*ca + sc*sa;
    m[3] = sc*cb; m[4] = sc*sb*sa + cc*ca; m[5] = sc*sb*ca - cc*sa;
    m[6] = -sb;   m[7] = cb*sa;            m[8] = cb*ca;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            q[3*i + j] = m[3*i] * g[j] + m[3*i + 1] * g[3 + j] + m[3*i + 2] * g[6 + j];
        }
    }
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            r[3*i + j] = k[3*i] * q[j] + k[3*i + 1] * q[3 + j] + k[3*i + 2] * q[6 + j];
        }
    }
    if (active == sent_active && (!active || std::equal(r, r + 9, sent))) {
        return 0;
    }
    retval = emcTrajSetWorkPlane(r, active);
    if (retval == 0) {
        sent_active = active;
        std::copy(r, r + 9, sent);
    }
    return retval;
}

// issues command immediately
static int emcTaskIssueCommand(NMLmsg * cmd)
{
    int retval = 0;
    int execRetval = 0;
    static char remote_tmpfilename[LINELEN];   // path to temporary file received from remote process

    if (NULL == cmd) {
        log_debug(EMC_DEBUG_TASK_ISSUE, "emcTaskIssueCommand() null command\n");
	return 0;
    }
    // Guarded here, not just inside log_debug(): its arguments are evaluated
    // before the call, and msg2str() encodes the whole message (and, the
    // first time, builds the display-ASCII updater, which prints a warning).
    if (emc_debug & EMC_DEBUG_TASK_ISSUE) {
        log_debug(EMC_DEBUG_TASK_ISSUE, "Issuing {} -- \t ({})\n", emcSymbolLookup(cmd->_type),
                                       emcCommandBuffer->msg2str(cmd));
    }
    switch (cmd->_type) {
	// general commands

    case EMC_OPERATOR_ERROR_TYPE:
	retval = emcOperatorError("%s", (reinterpret_cast<EMC_OPERATOR_ERROR *>(cmd))->error);
	break;

    case EMC_OPERATOR_TEXT_TYPE:
	retval = emcOperatorText("%s", (reinterpret_cast<EMC_OPERATOR_TEXT *>(cmd))->text);
	break;

    case EMC_OPERATOR_DISPLAY_TYPE:
	retval = emcOperatorDisplay("%s", (reinterpret_cast<EMC_OPERATOR_DISPLAY *>(cmd))->display);
	break;

    case EMC_SYSTEM_CMD_TYPE:
	retval = emcSystemCmd((reinterpret_cast<EMC_SYSTEM_CMD *>(cmd))->string);
	break;

	// joint commands

    case EMC_JOINT_HOME_TYPE:
	home_msg = reinterpret_cast<EMC_JOINT_HOME *>(cmd);
	homingWaiting = false; // default; set true below only if we actually issue a home
	{
	    const int target_joint = home_msg->joint;
	    if (!issuingQueuedCommand) {
		// Immediate command (the GUI Home button, halui, linuxcncrsh):
		// pass it straight through, exactly as before this sequencing
		// existed. Nothing calls emcTaskCheckPostconditions() for an
		// immediate command, so a mode dip taken here would never be
		// undone. See issuingQueuedCommand.
		retval = emcJointHome(target_joint);
		break;
	    }
	    // do_homing() (control.c) only advances while motion is in FREE
	    // mode, so a queued home while running in TELEOP/COORD would
	    // otherwise silently stall. Dip into FREE for the duration and
	    // restore whatever mode was active once homing finishes (or is
	    // found to have been rejected), invisibly to the task-level
	    // MDI/AUTO/MANUAL state.
	    homingPriorMode = emcStatus->motion.traj.mode;
	    if (homingPriorMode != EMC_TRAJ_MODE::FREE) {
		emcTrajSetMode(EMC_TRAJ_MODE::FREE);
	    }
	    homingWaitJoint = target_joint;
	    homingStarted = false;
	    homingIssueTime = etime();
	    homingRunsAtIssue = emcStatus->motion.homing_runs;
	    homingWaiting = true;
	    retval = emcJointHome(target_joint);
	    if (retval != 0) {
		// emcJointHome() rejected the request outright (e.g. an
		// invalid joint number) -- homing will never start, so the
		// WAITING_FOR_HOMING poll below would never run to undo the
		// FREE-mode dip either. Undo it here instead, or traj.mode
		// (and therefore task.mode, which determineMode() derives
		// from it) stays stuck at FREE/MANUAL until the operator
		// manually cycles mode again.
		homingWaiting = false;
		if (homingPriorMode != EMC_TRAJ_MODE::FREE) {
		    emcTrajSetMode(homingPriorMode);
		}
	    }
	}
	break;

    case EMC_JOINT_UNHOME_TYPE:
	// No sequencing here: with G28.3 dropped from this PR an unhome can
	// only arrive as an immediate command (the GUI, halui, linuxcncrsh),
	// never from the interpreter, so there is no queued path whose
	// trajectory mode would need dipping and restoring.
	unhome_msg = reinterpret_cast<EMC_JOINT_UNHOME *>(cmd);
	retval = emcJointUnhome(unhome_msg->joint);
	break;

    case EMC_JOG_CONT_TYPE:
	jog_cont_msg = reinterpret_cast<EMC_JOG_CONT *>(cmd);
	retval = emcJogCont(jog_cont_msg->joint_or_axis,
                            jog_cont_msg->vel,
                            jog_cont_msg->jjogmode);
	break;

    case EMC_JOG_STOP_TYPE:
	jog_stop_msg = reinterpret_cast<EMC_JOG_STOP *>(cmd);
	retval = emcJogStop(jog_stop_msg->joint_or_axis,
                            jog_stop_msg->jjogmode);
	break;

    case EMC_JOG_INCR_TYPE:
	jog_incr_msg = reinterpret_cast<EMC_JOG_INCR *>(cmd);
	retval = emcJogIncr(jog_incr_msg->joint_or_axis,
			    jog_incr_msg->incr,
                            jog_incr_msg->vel,
                            jog_incr_msg->jjogmode);
	break;

    case EMC_JOG_ABS_TYPE:
	jog_abs_msg = reinterpret_cast<EMC_JOG_ABS *>(cmd);
	retval = emcJogAbs(jog_abs_msg->joint_or_axis,
	                   jog_abs_msg->pos,
                           jog_abs_msg->vel,
                           jog_abs_msg->jjogmode);
	break;

    case EMC_JOINT_SET_BACKLASH_TYPE:
	set_backlash_msg = reinterpret_cast<EMC_JOINT_SET_BACKLASH *>(cmd);
	retval =
	    emcJointSetBacklash(set_backlash_msg->joint,
			       set_backlash_msg->backlash);
	break;

    case EMC_JOINT_SET_HOMING_PARAMS_TYPE:
	set_homing_params_msg = reinterpret_cast<EMC_JOINT_SET_HOMING_PARAMS *>(cmd);
	retval = emcJointSetHomingParams(set_homing_params_msg->joint,
					set_homing_params_msg->home,
					set_homing_params_msg->offset,
					set_homing_params_msg->home_final_vel,
					set_homing_params_msg->search_vel,
					set_homing_params_msg->latch_vel,
					set_homing_params_msg->search_dist,
					set_homing_params_msg->latch_dist,
					set_homing_params_msg->use_index,
					set_homing_params_msg->encoder_does_not_reset,
					set_homing_params_msg->ignore_limits,
					set_homing_params_msg->is_shared,
					set_homing_params_msg->home_sequence,
					set_homing_params_msg->volatile_home,
					set_homing_params_msg->locking_indexer,
					set_homing_params_msg->absolute_encoder);
	break;

    case EMC_JOINT_SET_FERROR_TYPE:
	set_ferror_msg = reinterpret_cast<EMC_JOINT_SET_FERROR *>(cmd);
	retval = emcJointSetFerror(set_ferror_msg->joint,
				  set_ferror_msg->ferror);
	break;

    case EMC_JOINT_SET_MIN_FERROR_TYPE:
	set_min_ferror_msg = reinterpret_cast<EMC_JOINT_SET_MIN_FERROR *>(cmd);
	retval = emcJointSetMinFerror(set_min_ferror_msg->joint,
				     set_min_ferror_msg->ferror);
	break;

    case EMC_JOINT_SET_MAX_POSITION_LIMIT_TYPE:
	set_max_limit_msg = reinterpret_cast<EMC_JOINT_SET_MAX_POSITION_LIMIT *>(cmd);
	retval = emcJointSetMaxPositionLimit(set_max_limit_msg->joint,
					    set_max_limit_msg->limit);
	break;

    case EMC_JOINT_SET_MIN_POSITION_LIMIT_TYPE:
	set_min_limit_msg = reinterpret_cast<EMC_JOINT_SET_MIN_POSITION_LIMIT *>(cmd);
	retval = emcJointSetMinPositionLimit(set_min_limit_msg->joint,
					    set_min_limit_msg->limit);
	break;

    case EMC_JOINT_HALT_TYPE:
	joint_halt_msg = reinterpret_cast<EMC_JOINT_HALT *>(cmd);
	retval = emcJointHalt(joint_halt_msg->joint);
	break;

    case EMC_JOINT_OVERRIDE_LIMITS_TYPE:
	joint_lim_msg = reinterpret_cast<EMC_JOINT_OVERRIDE_LIMITS *>(cmd);
	retval = emcJointOverrideLimits(joint_lim_msg->joint);
	break;

    case EMC_JOINT_LOAD_COMP_TYPE:
	joint_load_comp_msg = reinterpret_cast<EMC_JOINT_LOAD_COMP *>(cmd);
	retval = emcJointLoadComp(joint_load_comp_msg->joint,
				 joint_load_comp_msg->file,
				 joint_load_comp_msg->type);
	break;

	// traj commands

    case EMC_TRAJ_SET_SCALE_TYPE:
	emcTrajSetScaleMsg = reinterpret_cast<EMC_TRAJ_SET_SCALE *>(cmd);
	retval = emcTrajSetScale(emcTrajSetScaleMsg->scale);
	break;

    case EMC_TRAJ_SET_RAPID_SCALE_TYPE:
	emcTrajSetRapidScaleMsg = reinterpret_cast<EMC_TRAJ_SET_RAPID_SCALE *>(cmd);
	retval = emcTrajSetRapidScale(emcTrajSetRapidScaleMsg->scale);
	break;

    case EMC_TRAJ_SET_MAX_VELOCITY_TYPE:
	emcTrajSetMaxVelocityMsg = reinterpret_cast<EMC_TRAJ_SET_MAX_VELOCITY *>(cmd);
	retval = emcTrajSetMaxVelocity(emcTrajSetMaxVelocityMsg->velocity);
	break;

    case EMC_TRAJ_SET_SPINDLE_SCALE_TYPE:
	emcTrajSetSpindleScaleMsg = reinterpret_cast<EMC_TRAJ_SET_SPINDLE_SCALE *>(cmd);
	retval = emcTrajSetSpindleScale(emcTrajSetSpindleScaleMsg->spindle,
                                    emcTrajSetSpindleScaleMsg->scale);
	break;

    case EMC_TRAJ_SET_FO_ENABLE_TYPE:
	retval = emcTrajSetFOEnable((reinterpret_cast<EMC_TRAJ_SET_FO_ENABLE *>(cmd))->mode);  // feed override enable/disable
	break;

    case EMC_TRAJ_SET_FH_ENABLE_TYPE:
	retval = emcTrajSetFHEnable((reinterpret_cast<EMC_TRAJ_SET_FH_ENABLE *>(cmd))->mode); //feed hold enable/disable
	break;

    case EMC_TRAJ_SET_SO_ENABLE_TYPE:
	retval = emcTrajSetSOEnable((reinterpret_cast<EMC_TRAJ_SET_SO_ENABLE *>(cmd))->mode); //spindle speed override enable/disable
	break;

    case EMC_TRAJ_SET_VELOCITY_TYPE:
	emcTrajSetVelocityMsg = reinterpret_cast<EMC_TRAJ_SET_VELOCITY *>(cmd);
	retval = emcTrajSetVelocity(emcTrajSetVelocityMsg->velocity,
			emcTrajSetVelocityMsg->ini_maxvel);
	break;

    case EMC_TRAJ_SET_ACCELERATION_TYPE:
	emcTrajSetAccelerationMsg = reinterpret_cast<EMC_TRAJ_SET_ACCELERATION *>(cmd);
	retval = emcTrajSetAcceleration(emcTrajSetAccelerationMsg->acceleration);
	break;

    case EMC_TRAJ_LINEAR_MOVE_TYPE:
	emcTrajUpdateTag((reinterpret_cast<EMC_TRAJ_LINEAR_MOVE *>(cmd))->tag);
	emcTrajLinearMoveMsg = reinterpret_cast<EMC_TRAJ_LINEAR_MOVE *>(cmd);
        retval = emcTrajLinearMove(emcTrajLinearMoveMsg->end,
                                   emcTrajLinearMoveMsg->type, emcTrajLinearMoveMsg->vel,
                                   emcTrajLinearMoveMsg->ini_maxvel, emcTrajLinearMoveMsg->acc, emcTrajLinearMoveMsg->ini_maxjerk,
                                   emcTrajLinearMoveMsg->vlimit_scale,
                                   emcTrajLinearMoveMsg->indexer_jnum);
	break;

    case EMC_TRAJ_JOINT_MOVE_TYPE: {
	EMC_TRAJ_JOINT_MOVE *jm = reinterpret_cast<EMC_TRAJ_JOINT_MOVE *>(cmd);
	emcTrajUpdateTag(jm->tag);
	retval = emcTrajJointMove(jm->end, jm->joints, jm->have_joints, jm->seconds,
				  jm->path_type, jm->path_start, jm->path_end,
				  jm->path_length, jm->vel, jm->acc);
	break;
    }

    case EMC_TRAJ_CIRCULAR_MOVE_TYPE:
	emcTrajUpdateTag((reinterpret_cast<EMC_TRAJ_LINEAR_MOVE *>(cmd))->tag);
	emcTrajCircularMoveMsg = reinterpret_cast<EMC_TRAJ_CIRCULAR_MOVE *>(cmd);
        retval = emcTrajCircularMove(emcTrajCircularMoveMsg->end,
                emcTrajCircularMoveMsg->center, emcTrajCircularMoveMsg->normal,
                emcTrajCircularMoveMsg->turn, emcTrajCircularMoveMsg->type,
                emcTrajCircularMoveMsg->vel,
                emcTrajCircularMoveMsg->ini_maxvel,
                emcTrajCircularMoveMsg->acc, emcTrajCircularMoveMsg->ini_maxjerk,
                emcTrajCircularMoveMsg->vlimit_scale);
	break;

    case EMC_TRAJ_DELAY_TYPE:
	emcTrajDelayMsg = reinterpret_cast<EMC_TRAJ_DELAY *>(cmd);
	// set the timeout clock to expire at 'now' + delay time
	taskExecDelayTimeout = etime() + emcTrajDelayMsg->delay;
	retval = 0;
	break;

    case EMC_TRAJ_SET_TERM_COND_TYPE:
	emcTrajSetTermCondMsg = reinterpret_cast<EMC_TRAJ_SET_TERM_COND *>(cmd);
	retval = emcTrajSetTermCond(emcTrajSetTermCondMsg->cond, emcTrajSetTermCondMsg->tolerance);
	/* G64_R_PLANNER: a G64 R word piggybacks the planner request here so it
	 * is applied in program order. Sentinels (<0) mean "leave unchanged".
	 * The message carries INTENT only: 0 = trapezoidal, >=1 = "the smooth
	 * (jerk-limited) planner". Which smooth planner that is comes from
	 * [TRAJ]SMOOTH_PLANNER, so part programs never name an implementation
	 * and stay valid when the machine's planner changes. The motion side
	 * applies the switch via the defer-until-idle guard. */
	if (retval == 0 && emcTrajSetTermCondMsg->planner_type >= 0) {
	    if (emcTrajSetTermCondMsg->planner_type == 0) {
	        emcTrajPlannerType(0);
	    } else {
	        int smooth = emcTrajGetSmoothPlanner();
	        if (smooth < 1) {
	            emcOperatorError(_("G64 R>0: no smooth planner available on this machine - set [TRAJ]MAX_LINEAR_JERK / [TRAJ]SMOOTH_PLANNER"));
	        } else {
	            emcTrajPlannerType(smooth);
	        }
	    }
	}
	if (retval == 0 && emcTrajSetTermCondMsg->scurve_peak_scale >= 0.0)
	    emcTrajSetScurvePeakScale(emcTrajSetTermCondMsg->scurve_peak_scale);
	break;

    case EMC_TRAJ_SET_SPINDLESYNC_TYPE:
        emcTrajSetSpindlesyncMsg = reinterpret_cast<EMC_TRAJ_SET_SPINDLESYNC *>(cmd);
        retval = emcTrajSetSpindleSync(emcTrajSetSpindlesyncMsg->spindle, emcTrajSetSpindlesyncMsg->feed_per_revolution, emcTrajSetSpindlesyncMsg->velocity_mode, emcTrajSetSpindlesyncMsg->angular_offset_degrees);
        break;

    case EMC_TRAJ_SET_OFFSET_TYPE: {
	// update tool offset
	EMC_TRAJ_SET_OFFSET *msg = reinterpret_cast<EMC_TRAJ_SET_OFFSET *>(cmd);
	emcStatus->task.toolOffset = msg->offset;
        retval = emcTrajSetOffset(emcStatus->task.toolOffset,
                                  msg->have_point ? &msg->point : nullptr);
	break;
    }

    case EMC_TRAJ_SET_ROTATION_TYPE: {
        EMC_TRAJ_SET_ROTATION *rot = reinterpret_cast<EMC_TRAJ_SET_ROTATION *>(cmd);
        emcStatus->task.rotation_xy = rot->rotation;
        emcStatus->task.rotation_yz = rot->rotation_yz;
        emcStatus->task.rotation_zx = rot->rotation_zx;
        retval = sendWorkPlane();
        break;
    }

    case EMC_TRAJ_SET_G68_TYPE: {
        EMC_TRAJ_SET_G68 *g68 = reinterpret_cast<EMC_TRAJ_SET_G68 *>(cmd);
        emcStatus->task.g68_offset = g68->origin;
        for (int i = 0; i < 9; i++) { emcStatus->task.g68_rotation[i] = g68->rotation[i]; }
        emcStatus->task.g68_active = g68->active;
        emcStatus->task.g68_kins_offset = g68->kins_offset;
        for (int i = 0; i < 9; i++) { emcStatus->task.g68_kins_rotation[i] = g68->kins_rotation[i]; }
        retval = sendWorkPlane();
        break;
    }

    case EMC_TRAJ_SET_G5X_TYPE:
	// struct-copy program origin
	emcStatus->task.g5x_offset = (reinterpret_cast<EMC_TRAJ_SET_G5X *>(cmd))->origin;
        emcStatus->task.g5x_index = (reinterpret_cast<EMC_TRAJ_SET_G5X *>(cmd))->g5x_index;
	retval = 0;
	break;
    case EMC_TRAJ_SET_G92_TYPE:
	// struct-copy program origin
	emcStatus->task.g92_offset = (reinterpret_cast<EMC_TRAJ_SET_G92 *>(cmd))->origin;
	retval = 0;
	break;
    case EMC_TRAJ_CLEAR_PROBE_TRIPPED_FLAG_TYPE:
	retval = emcTrajClearProbeTrippedFlag();
	break;

    case EMC_TRAJ_PROBE_TYPE:
	retval = emcTrajProbe(
	    (reinterpret_cast<EMC_TRAJ_PROBE *>(cmd))->pos,
	    (reinterpret_cast<EMC_TRAJ_PROBE *>(cmd))->type,
	    (reinterpret_cast<EMC_TRAJ_PROBE *>(cmd))->vel,
            (reinterpret_cast<EMC_TRAJ_PROBE *>(cmd))->ini_maxvel,
	    (reinterpret_cast<EMC_TRAJ_PROBE *>(cmd))->acc,
	    (reinterpret_cast<EMC_TRAJ_PROBE *>(cmd))->ini_maxjerk,
            (reinterpret_cast<EMC_TRAJ_PROBE *>(cmd))->vlimit_scale,
            (reinterpret_cast<EMC_TRAJ_PROBE *>(cmd))->probe_type);
	break;

    case EMC_AUX_INPUT_WAIT_TYPE:
	emcAuxInputWaitMsg = reinterpret_cast<EMC_AUX_INPUT_WAIT *>(cmd);
	if (emcAuxInputWaitMsg->timeout == WAIT_MODE_IMMEDIATE) { //nothing to do, CANON will get the needed value when asked by the interp
	    emcStatus->task.input_timeout = 0; // no timeout can occur
	    emcAuxInputWaitIndex = -1;
	    taskExecDelayTimeout = 0.0;
	} else {
	    emcAuxInputWaitType = emcAuxInputWaitMsg->wait_type; // remember what we are waiting for
	    emcAuxInputWaitIndex = emcAuxInputWaitMsg->index; // remember the input to look at
	    emcStatus->task.input_timeout = 2; // set timeout flag, gets cleared if input changes before timeout happens
	    // set the timeout clock to expire at 'now' + delay time
	    taskExecDelayTimeout = etime() + emcAuxInputWaitMsg->timeout;
	}
	break;

    case EMC_SPINDLE_WAIT_ORIENT_COMPLETE_TYPE:
	wait_spindle_orient_complete_msg = reinterpret_cast<EMC_SPINDLE_WAIT_ORIENT_COMPLETE *>(cmd);
	taskExecDelayTimeout = etime() + wait_spindle_orient_complete_msg->timeout;
	break;

    case EMC_TRAJ_RIGID_TAP_TYPE:
	emcTrajUpdateTag((reinterpret_cast<EMC_TRAJ_LINEAR_MOVE *>(cmd))->tag);
	retval = emcTrajRigidTap((reinterpret_cast<EMC_TRAJ_RIGID_TAP *>(cmd))->pos,
	        (reinterpret_cast<EMC_TRAJ_RIGID_TAP *>(cmd))->vel,
		(reinterpret_cast<EMC_TRAJ_RIGID_TAP *>(cmd))->ini_maxvel,
		(reinterpret_cast<EMC_TRAJ_RIGID_TAP *>(cmd))->acc,
		(reinterpret_cast<EMC_TRAJ_RIGID_TAP *>(cmd))->ini_maxjerk,
		(reinterpret_cast<EMC_TRAJ_RIGID_TAP *>(cmd))->scale);
	break;

    case EMC_TRAJ_SET_TELEOP_ENABLE_TYPE:
	if ((reinterpret_cast<EMC_TRAJ_SET_TELEOP_ENABLE *>(cmd))->enable) {
	    retval = emcTrajSetMode(EMC_TRAJ_MODE::TELEOP);
	} else {
	    retval = emcTrajSetMode(EMC_TRAJ_MODE::FREE);
	}
	break;

    case EMC_TRAJ_SET_JOG_FRAME_TYPE:
        retval = emcTrajSetJogFrame((reinterpret_cast<EMC_TRAJ_SET_JOG_FRAME *>(cmd))->frame);
        break;

    case EMC_MOTION_SET_AOUT_TYPE:
	retval = emcMotionSetAout((reinterpret_cast<EMC_MOTION_SET_AOUT *>(cmd))->index,
				  (reinterpret_cast<EMC_MOTION_SET_AOUT *>(cmd))->start,
				  (reinterpret_cast<EMC_MOTION_SET_AOUT *>(cmd))->end,
				  (reinterpret_cast<EMC_MOTION_SET_AOUT *>(cmd))->now);
	break;

    case EMC_MOTION_SET_DOUT_TYPE:
	retval = emcMotionSetDout((reinterpret_cast<EMC_MOTION_SET_DOUT *>(cmd))->index,
				  (reinterpret_cast<EMC_MOTION_SET_DOUT *>(cmd))->start,
				  (reinterpret_cast<EMC_MOTION_SET_DOUT *>(cmd))->end,
				  (reinterpret_cast<EMC_MOTION_SET_DOUT *>(cmd))->now);
	break;

    case EMC_MOTION_ADAPTIVE_TYPE:
	retval = emcTrajSetAFEnable((reinterpret_cast<EMC_MOTION_ADAPTIVE *>(cmd))->status);
	break;

    case EMC_SET_DEBUG_TYPE:
	/* set the debug level here */
	emc_debug = (reinterpret_cast<EMC_SET_DEBUG *>(cmd))->debug;
	/* and motion */
	emcMotionSetDebug(emc_debug);
	/* and reflect it in the status-- this isn't updated continually */
	emcStatus->debug = emc_debug;
	break;

	// unimplemented ones

	// IO commands

    case EMC_SPINDLE_SPEED_TYPE:
	spindle_speed_msg = reinterpret_cast<EMC_SPINDLE_SPEED *>(cmd);
	retval = emcSpindleSpeed(spindle_speed_msg->spindle, spindle_speed_msg->speed,
			spindle_speed_msg->factor, spindle_speed_msg->xoffset);
	break;

    case EMC_SPINDLE_ORIENT_TYPE:
	spindle_orient_msg = reinterpret_cast<EMC_SPINDLE_ORIENT *>(cmd);
	retval = emcSpindleOrient(spindle_orient_msg->spindle, spindle_orient_msg->orientation,
			spindle_orient_msg->mode);
	break;

    case EMC_SPINDLE_ON_TYPE:
	spindle_on_msg = reinterpret_cast<EMC_SPINDLE_ON *>(cmd);
	retval = emcSpindleOn(spindle_on_msg->spindle, spindle_on_msg->speed,
			spindle_on_msg->factor, spindle_on_msg->xoffset, spindle_on_msg->wait_for_spindle_at_speed);
	break;

    case EMC_SPINDLE_OFF_TYPE:
    spindle_off_msg = reinterpret_cast<EMC_SPINDLE_OFF *>(cmd);
	retval = emcSpindleOff(spindle_off_msg->spindle, spindle_off_msg->wait_for_spindle_at_speed);
	break;

    case EMC_SPINDLE_BRAKE_RELEASE_TYPE:
    spindle_brake_release_msg = reinterpret_cast<EMC_SPINDLE_BRAKE_RELEASE *>(cmd);
	retval = emcSpindleBrakeRelease(spindle_brake_release_msg->spindle);
	break;

    case EMC_SPINDLE_INCREASE_TYPE:
    spindle_increase_msg = reinterpret_cast<EMC_SPINDLE_INCREASE *>(cmd);
	retval = emcSpindleIncrease(spindle_increase_msg->spindle);
	break;

    case EMC_SPINDLE_DECREASE_TYPE:
    spindle_decrease_msg = reinterpret_cast<EMC_SPINDLE_DECREASE *>(cmd);
    retval = emcSpindleDecrease(spindle_decrease_msg->spindle);
	break;

    case EMC_SPINDLE_CONSTANT_TYPE:
    spindle_constant_msg = reinterpret_cast<EMC_SPINDLE_CONSTANT *>(cmd);
    retval = emcSpindleConstant(spindle_constant_msg->spindle);
	break;

    case EMC_SPINDLE_BRAKE_ENGAGE_TYPE:
    spindle_brake_engage_msg = reinterpret_cast<EMC_SPINDLE_BRAKE_ENGAGE *>(cmd);
    retval = emcSpindleBrakeEngage(spindle_brake_engage_msg->spindle);
	break;

    case EMC_COOLANT_MIST_ON_TYPE:
	retval = emcCoolantMistOn();
	break;

    case EMC_COOLANT_MIST_OFF_TYPE:
	retval = emcCoolantMistOff();
	break;

    case EMC_COOLANT_FLOOD_ON_TYPE:
	retval = emcCoolantFloodOn();
	break;

    case EMC_COOLANT_FLOOD_OFF_TYPE:
	retval = emcCoolantFloodOff();
	break;

    case EMC_TOOL_PREPARE_TYPE:
	tool_prepare_msg = reinterpret_cast<EMC_TOOL_PREPARE *>(cmd);
	retval = emcToolPrepare(tool_prepare_msg->tool);
	break;

    case EMC_TOOL_LOAD_TYPE:
	retval = emcToolLoad();
	break;

    case EMC_TOOL_LOAD_TOOL_TABLE_TYPE:
	load_tool_table_msg = reinterpret_cast<EMC_TOOL_LOAD_TOOL_TABLE *>(cmd);
	retval = emcToolLoadToolTable(load_tool_table_msg->file);
	break;

    case EMC_TOOL_SET_OFFSET_TYPE:
	emc_tool_set_offset_msg = reinterpret_cast<EMC_TOOL_SET_OFFSET *>(cmd);
	retval = emcToolSetOffset(emc_tool_set_offset_msg->toolno,
                                  emc_tool_set_offset_msg->offset,
                                  emc_tool_set_offset_msg->diameter,
                                  emc_tool_set_offset_msg->frontangle,
                                  emc_tool_set_offset_msg->backangle,
                                  emc_tool_set_offset_msg->orientation);
	break;

    case EMC_TOOL_SET_NUMBER_TYPE:
	emc_tool_set_number_msg = reinterpret_cast<EMC_TOOL_SET_NUMBER *>(cmd);
	retval = emcToolSetNumber(emc_tool_set_number_msg->tool);
	break;

	// task commands

    case EMC_TASK_ABORT_TYPE:
	// abort everything
	emcTaskAbort();
	// KLUDGE call motion abort before state restore to make absolutely sure no
	// stray restore commands make it down to motion
	emcMotionAbort();
	// Then call state restore to update the interpreter
	emcTaskStateRestore();
        emcIoAbort(EMC_ABORT::TASK_ABORT);
    for (int s = 0; s < emcStatus->motion.traj.spindles; s++) emcSpindleAbort(s);
	mdi_execute_abort();
	emcAbortCleanup(EMC_ABORT::TASK_ABORT);
	retval = 0;
	break;

	// mode and state commands

    case EMC_TASK_SET_MODE_TYPE:
	mode_msg = reinterpret_cast<EMC_TASK_SET_MODE *>(cmd);
	if (emcStatus->task.mode == EMC_TASK_MODE::AUTO &&
	    emcStatus->task.interpState != EMC_TASK_INTERP::IDLE &&
	    mode_msg->mode != EMC_TASK_MODE::AUTO) {
	    emcOperatorError(_("Can't switch mode while mode is AUTO and interpreter is not IDLE"));
	} else { // we can honour the modeswitch
	    if (mode_msg->mode == EMC_TASK_MODE::MANUAL &&
		emcStatus->task.mode != EMC_TASK_MODE::MANUAL) {
		// leaving auto or mdi mode for manual

		/*! \todo FIXME-- duplicate code for abort,
	        also near end of main, when aborting on subordinate errors,
	        and in emcTaskExecute() */

		// abort motion
		emcTaskAbort();
		mdi_execute_abort();

		// without emcTaskPlanClose(), a new run command resumes at
		// aborted line-- feature that may be considered later
		{
		    int was_open = taskplanopen;
		    emcTaskPlanClose();
		    if (emc_debug & EMC_DEBUG_INTERP && was_open) {
			log_info("emcTaskPlanClose() called at {}:{}\n",
			    __FILE__, __LINE__);
		    }
		}

		// clear out the pending command
		emcTaskCommand = NULL;
                emcStatus->task.currentLine = 0;

		// clear out the interpreter state
		emcStatus->task.interpState = EMC_TASK_INTERP::IDLE;
		emcStatus->task.execState = EMC_TASK_EXEC::DONE;
		emcStatus->motion.traj.single_stepping = 0;
		stepping = 0;
		steppingWait = 0;

		// now queue up command to resynch interpreter
		emcTaskFlushForSynch();
	    }
	    retval = emcTaskSetMode(mode_msg->mode);
	}
	break;

    case EMC_TASK_SET_STATE_TYPE:
	state_msg = reinterpret_cast<EMC_TASK_SET_STATE *>(cmd);
	retval = emcTaskSetState(state_msg->state);
	break;

	// interpreter commands

    case EMC_TASK_PLAN_CLOSE_TYPE:
        retval = emcTaskPlanClose();
	if (retval > INTERP_MIN_ERROR) {
	    emcOperatorError(_("failed to close file"));
	    retval = -1;
	} else {
	    retval = 0;
        }
        /* delete temporary copy of remote file if it exists */
	if(remote_tmpfilename[0])
            unlink(remote_tmpfilename);
        break;

    case EMC_TASK_PLAN_OPEN_TYPE:
        open_msg = reinterpret_cast<EMC_TASK_PLAN_OPEN *>(cmd);

        /* receive file in chunks from remote process via open_msg->remote_buffer */
        if(open_msg->remote_filesize > 0) {
            static size_t received;             // amount of bytes of file received, yet
            static int fd;                      // temporary file

            /* got empty chunk? */
	    if(open_msg->remote_buffersize == 0) {
		log_error("EMC_TASK_PLAN_OPEN received empty chunk from remote process.\n");
		retval = -1;
		break;
	    }

	    /* this chunk belongs to a new file? */
	    if(received == 0) {
                /* create new tempfile */
		snprintf(remote_tmpfilename, LINELEN, EMC2_TMP_DIR "/%s.XXXXXX", basename(open_msg->file));
		if((fd = mkstemp(remote_tmpfilename)) < 0) {
                    log_error("mkstemp({}) error: {}", remote_tmpfilename, strerror(errno));
		    retval = -1;
		    break;
		}
	    }

	    /* write chunk to tempfile */
            size_t bytes_written = write(fd, open_msg->remote_buffer, open_msg->remote_buffersize);
	    if(bytes_written < open_msg->remote_buffersize) {
		log_error("fwrite({}) error: {}", remote_tmpfilename, strerror(errno));
		retval = -1;
		break;
	    }
	    /* record data written */
	    received += bytes_written;

	    /* not the last chunk? */
	    if(received < open_msg->remote_filesize) {
		/* we're done here for now */
		retval = 0;
		break;
	    }
	    /* all chunks received - reset byte counter */
	    received = 0;
	    /* close file */
	    close(fd);
	    /* change filename to newly written local tmp file */
	    rtapi_strxcpy(open_msg->file, remote_tmpfilename);
	}

	/* open local file */
	retval = emcTaskPlanOpen(open_msg->file);
	if (retval > INTERP_MIN_ERROR) {
	    retval = -1;
	}
	if (-1 == retval) {
	    emcOperatorError(_("can't open %s"), open_msg->file);
	} else {
	    rtapi_strxcpy(emcStatus->task.file, open_msg->file);
	    retval = 0;
	}
	break;

    case EMC_TASK_PLAN_EXECUTE_TYPE:
	emcStatus->motion.traj.single_stepping = 0;
	stepping = 0;
	steppingWait = 0;
	execute_msg = reinterpret_cast<EMC_TASK_PLAN_EXECUTE *>(cmd);
        if (!all_homed() && !no_force_homing) { //!no_force_homing = force homing before MDI
            emcOperatorError(_("Can't issue MDI command when not homed"));
            retval = -1;
            break;
        }
        if (emcStatus->task.mode != EMC_TASK_MODE::MDI) {
            emcOperatorError(_("Must be in MDI mode to issue MDI command"));
            retval = -1;
            break;
        }
	// track interpState also during MDI - it might be an oword sub call
	emcStatus->task.interpState = EMC_TASK_INTERP::READING;

	if (execute_msg->command[0] != 0) {
	    char * command = execute_msg->command;
	    if (command[0] == (char) 0xff) {
		// Empty command received. Consider it is NULL
		command = NULL;
	    } else {
		// record initial MDI command
		rtapi_strxcpy(emcStatus->task.command, execute_msg->command);
	    }

	    int level = emcTaskPlanLevel();
	    if (emcStatus->task.mode == EMC_TASK_MODE::MDI) {
		if (mdi_execute_level < 0)
		    mdi_execute_level = level;
	    }

	    execRetval = emcTaskPlanExecute(command, 0);
            execRetval = canon_refusal(execRetval, false);

	    level = emcTaskPlanLevel();

	    if (emcStatus->task.mode == EMC_TASK_MODE::MDI) {
		if (mdi_execute_level == level) {
		    mdi_execute_level = -1;
		} else if (level > 0) {
		    // Still insude call. Need another execute(0) call
		    // but only if we didn't encounter an error
		    if (execRetval == INTERP_ERROR) {
			mdi_execute_next = 0;
		    } else {
			mdi_execute_next = 1;
		    }
		}
	    }
	    switch (execRetval) {

	    case INTERP_EXECUTE_FINISH:
		// Flag MDI wait
		mdi_execute_wait = 1;
		// need to flush execution, so signify no more reading
		// until all is done
		emcTaskPlanSetWait();
		// and resynch the interpreter WM
		emcTaskQueueTaskPlanSynchCmd();
		// it's success, so retval really is 0
		retval = 0;
		break;

	    case INTERP_ERROR:
		// emcStatus->task.interpState =  EMC_TASK_INTERP::WAITING;
		interp_list.clear();
		// abort everything
		emcTaskAbort();
		emcIoAbort(EMC_ABORT::INTERPRETER_ERROR_MDI);
	    for (int s = 0; s < emcStatus->motion.traj.spindles; s++) emcSpindleAbort(s);
		mdi_execute_abort(); // sets emcStatus->task.interpState to  EMC_TASK_INTERP::IDLE
		emcAbortCleanup(EMC_ABORT::INTERPRETER_ERROR_MDI, "interpreter error during MDI");
		queuedMdiAborted = issuingQueuedCommand;
		retval = -1;
		break;

	    case INTERP_EXIT:
	    case INTERP_ENDFILE:
	    case INTERP_FILE_NOT_OPEN:
		// this caused the error msg on M2 in MDI mode - execRetval == INTERP_EXIT which is would be ok (I think). mah
		retval = -1;
		break;

	    default:
		// other codes are OK
		retval = 0;
	    }
	}
	break;

    case EMC_TASK_PLAN_RUN_TYPE:
        if (!all_homed() && !no_force_homing) { //!no_force_homing = force homing before Auto
            emcOperatorError(_("Can't run a program when not homed"));
            retval = -1;
            break;
        }
	emcStatus->motion.traj.single_stepping = 0;
	stepping = 0;
	steppingWait = 0;
	if (!taskplanopen && emcStatus->task.file[0] != 0) {
	    emcTaskPlanOpen(emcStatus->task.file);
	}
	run_msg = reinterpret_cast<EMC_TASK_PLAN_RUN *>(cmd);
	programStartLine = run_msg->line;
	emcStatus->task.interpState = EMC_TASK_INTERP::READING;
	emcStatus->task.task_paused = 0;
	retval = 0;
	break;

    case EMC_TASK_PLAN_PAUSE_TYPE:
	emcTrajPause();
	if (emcStatus->task.interpState != EMC_TASK_INTERP::PAUSED) {
	    interpResumeState = emcStatus->task.interpState;
	}
	emcStatus->task.interpState = EMC_TASK_INTERP::PAUSED;
	emcStatus->task.task_paused = 1;
	retval = 0;
	break;

    case EMC_TASK_PLAN_OPTIONAL_STOP_TYPE:
	if (GET_OPTIONAL_PROGRAM_STOP() == ON) {
	    emcTrajPause();
	    if (emcStatus->task.interpState != EMC_TASK_INTERP::PAUSED) {
		interpResumeState = emcStatus->task.interpState;
	    }
	    emcStatus->task.interpState = EMC_TASK_INTERP::PAUSED;
	    emcStatus->task.task_paused = 1;
	}
	retval = 0;
	break;

    case EMC_TASK_PLAN_REVERSE_TYPE:
	emcTrajReverse();
	retval = 0;
	break;

    case EMC_TASK_PLAN_FORWARD_TYPE:
	emcTrajForward();
	retval = 0;
	break;

    case EMC_TASK_PLAN_RESUME_TYPE:
	emcTrajResume();
	emcStatus->task.interpState = interpResumeState;
	emcStatus->task.task_paused = 0;
	emcStatus->motion.traj.single_stepping = 0;
	stepping = 0;
	steppingWait = 0;
	retval = 0;
	break;

    case EMC_TASK_PLAN_END_TYPE:
	retval = 0;
	break;

    case EMC_TASK_PLAN_INIT_TYPE:
	retval = emcTaskPlanInit();
	if (retval > INTERP_MIN_ERROR) {
	    retval = -1;
	}
	break;

    case EMC_TASK_PLAN_SYNCH_TYPE:
	retval = emcTaskPlanSynch();
	if (retval > INTERP_MIN_ERROR) {
	    retval = -1;
	}
	break;

    case EMC_TASK_PLAN_SET_OPTIONAL_STOP_TYPE:
	os_msg = reinterpret_cast<EMC_TASK_PLAN_SET_OPTIONAL_STOP *>(cmd);
	emcTaskPlanSetOptionalStop(os_msg->state);
	retval = 0;
	break;

    case EMC_TASK_PLAN_SET_BLOCK_DELETE_TYPE:
	bd_msg = reinterpret_cast<EMC_TASK_PLAN_SET_BLOCK_DELETE *>(cmd);
	emcTaskPlanSetBlockDelete(bd_msg->state);
	retval = 0;
	break;

    case EMC_TRAJ_SELECT_KINS_TYPE:
	kSwitch_msg = static_cast<EMC_TRAJ_SELECT_KINS *>(cmd);
	retval =  emcSelectKinsType(kSwitch_msg->switchkins_type);
	break;

     default:
	// unrecognized command
	if (emc_debug & EMC_DEBUG_TASK_ISSUE) {
	    log_error("ignoring issue of unknown command {}:{}\n",
	            (int)cmd->_type, emc_symbol_lookup(cmd->_type));
	}
	retval = 0;		// don't consider this an error
	break;
    }

    if (retval == -1) {
	if (emc_debug & EMC_DEBUG_TASK_ISSUE) {
	    log_error("error executing command {}:{}\n", (int)cmd->_type,
	            emc_symbol_lookup(cmd->_type));
	}
    }
    /* debug */
    if ((emc_debug & EMC_DEBUG_TASK_ISSUE) && retval) {
    	log_info("emcTaskIssueCommand() returning: {}\n", retval);
    }
    return retval;
}

/*
   emcTaskCheckPostconditions() is called for commands on the interp_list.
   Immediate commands, i.e., commands sent from calls to emcTaskIssueCommand()
   in emcTaskPlan() directly, are not handled here.

   The return value is a state for emcTaskExecute() to wait on, e.g.,
   EMC_TASK_EXEC::WAITING_FOR_MOTION, after the command has finished and
   before any other commands can be sent out.
   */
static EMC_TASK_EXEC emcTaskCheckPostconditions(NMLmsg * cmd)
{
    if (NULL == cmd) {
	return EMC_TASK_EXEC::DONE;
    }

    switch (cmd->_type) {
    case EMC_OPERATOR_ERROR_TYPE:
    case EMC_OPERATOR_TEXT_TYPE:
    case EMC_OPERATOR_DISPLAY_TYPE:
	return EMC_TASK_EXEC::DONE;
	break;

    case EMC_SYSTEM_CMD_TYPE:
	return EMC_TASK_EXEC::WAITING_FOR_SYSTEM_CMD;
	break;

    case EMC_TRAJ_JOINT_MOVE_TYPE:
    case EMC_TRAJ_LINEAR_MOVE_TYPE:
    case EMC_TRAJ_CIRCULAR_MOVE_TYPE:
    case EMC_TRAJ_SET_VELOCITY_TYPE:
    case EMC_TRAJ_SET_ACCELERATION_TYPE:
    case EMC_TRAJ_SET_TERM_COND_TYPE:
    case EMC_TRAJ_SET_SPINDLESYNC_TYPE:
    case EMC_TRAJ_SET_OFFSET_TYPE:
    case EMC_TRAJ_SET_G5X_TYPE:
    case EMC_TRAJ_SET_G92_TYPE:
    case EMC_TRAJ_SET_ROTATION_TYPE:
    case EMC_TRAJ_SET_G68_TYPE:
    case EMC_TRAJ_PROBE_TYPE:
    case EMC_TRAJ_RIGID_TAP_TYPE:
    case EMC_TRAJ_CLEAR_PROBE_TRIPPED_FLAG_TYPE:
    case EMC_TRAJ_SET_TELEOP_ENABLE_TYPE:
    case EMC_TRAJ_SET_JOG_FRAME_TYPE:
    case EMC_TRAJ_SET_FO_ENABLE_TYPE:
    case EMC_TRAJ_SET_FH_ENABLE_TYPE:
    case EMC_TRAJ_SET_SO_ENABLE_TYPE:
	return EMC_TASK_EXEC::DONE;
	break;

    case EMC_TOOL_PREPARE_TYPE:
    case EMC_TOOL_LOAD_TYPE:
    case EMC_TOOL_LOAD_TOOL_TABLE_TYPE:
    case EMC_TOOL_SET_OFFSET_TYPE:
    case EMC_TOOL_SET_NUMBER_TYPE:
    case EMC_SPINDLE_SPEED_TYPE:
    case EMC_SPINDLE_ON_TYPE:
    case EMC_SPINDLE_OFF_TYPE:
    case EMC_SPINDLE_ORIENT_TYPE:
	case EMC_COOLANT_MIST_ON_TYPE:
    case EMC_COOLANT_MIST_OFF_TYPE:
    case EMC_COOLANT_FLOOD_ON_TYPE:
    case EMC_COOLANT_FLOOD_OFF_TYPE:
	return EMC_TASK_EXEC::DONE;
	break;

    case EMC_TASK_PLAN_RUN_TYPE:
    case EMC_TASK_PLAN_PAUSE_TYPE:
    case EMC_TASK_PLAN_END_TYPE:
    case EMC_TASK_PLAN_INIT_TYPE:
    case EMC_TASK_PLAN_SYNCH_TYPE:
    case EMC_TASK_PLAN_EXECUTE_TYPE:
    case EMC_TASK_PLAN_OPTIONAL_STOP_TYPE:
	return EMC_TASK_EXEC::DONE;
	break;

    case EMC_SPINDLE_WAIT_ORIENT_COMPLETE_TYPE:
	return EMC_TASK_EXEC::WAITING_FOR_SPINDLE_ORIENTED;
	break;

    case EMC_JOINT_HOME_TYPE:
	// homingWaiting is false when the command was passed straight through
	// as an immediate command (see issuingQueuedCommand) -- the sequencing
	// did not run, so there is nothing to wait for.
	return homingWaiting ? EMC_TASK_EXEC::WAITING_FOR_HOMING : EMC_TASK_EXEC::DONE;
	break;

    case EMC_TRAJ_DELAY_TYPE:
    case EMC_AUX_INPUT_WAIT_TYPE:
	return EMC_TASK_EXEC::WAITING_FOR_DELAY;
	break;

    case EMC_MOTION_SET_AOUT_TYPE:
    case EMC_MOTION_SET_DOUT_TYPE:
    case EMC_MOTION_ADAPTIVE_TYPE:
	return EMC_TASK_EXEC::DONE;
	break;

    case EMC_TRAJ_SELECT_KINS_TYPE:
	return EMC_TASK_EXEC::WAITING_FOR_KINS_SWITCH;
	break;

    default:
	// unrecognized command
	if (emc_debug & EMC_DEBUG_TASK_ISSUE) {
	    log_error("postconditions: unrecognized command {}:{}\n",
	            (int)cmd->_type, emc_symbol_lookup(cmd->_type));
	}
	return EMC_TASK_EXEC::DONE;
	break;
    }
    return EMC_TASK_EXEC::DONE; // unreached
}

/*
  STEPPING_CHECK() is a macro that prefaces a switch-case with a check
  for stepping. If stepping is active, it waits until the step has been
  given, then falls through to the rest of the case statement.
*/

#define STEPPING_CHECK()                                                   \
if (stepping) {                                                            \
  if (! steppingWait) {                                                    \
    steppingWait = 1;                                                      \
    steppedLine = emcStatus->task.currentLine;                             \
  }                                                                        \
  else {                                                                   \
    if (emcStatus->task.currentLine != steppedLine) {                      \
      break;                                                               \
    }                                                                      \
  }                                                                        \
}

// executor function
static int emcTaskExecute(void)
{
    int retval = 0;
    int status;			// status of child from EMC_SYSTEM_CMD
    pid_t pid;			// pid returned from waitpid()

    // first check for an abandoned system command and abort it
    if (emcSystemCmdPid != 0 &&
	emcStatus->task.execState !=
	EMC_TASK_EXEC::WAITING_FOR_SYSTEM_CMD) {
	log_debug(EMC_DEBUG_TASK_ISSUE, "emcSystemCmd: abandoning process {}\n",
	                               emcSystemCmdPid);
	kill(emcSystemCmdPid, SIGINT);
	emcSystemCmdPid = 0;
    }

    switch (emcStatus->task.execState) {
    case EMC_TASK_EXEC::ERROR:

	/*! \todo FIXME-- duplicate code for abort,
	   also near end of main, when aborting on subordinate errors,
	   and in emcTaskIssueCommand() */

	// abort everything
	emcTaskAbort();
        emcIoAbort(EMC_ABORT::TASK_EXEC_ERROR);
    for (int s = 0; s < emcStatus->motion.traj.spindles; s++) emcSpindleAbort(s);
	mdi_execute_abort();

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

	// clear out pending command
	emcTaskCommand = NULL;
	interp_list.clear();
	emcAbortCleanup(EMC_ABORT::TASK_EXEC_ERROR);
        emcStatus->task.currentLine = 0;

	// clear out the interpreter state
	emcStatus->task.interpState = EMC_TASK_INTERP::IDLE;
	emcStatus->task.execState = EMC_TASK_EXEC::DONE;
	emcStatus->motion.traj.single_stepping = 0;
	stepping = 0;
	steppingWait = 0;

	// now queue up command to resynch interpreter
	emcTaskQueueTaskPlanSynchCmd();

	retval = -1;
	break;

    case EMC_TASK_EXEC::DONE:
	STEPPING_CHECK();
	if (!emcStatus->motion.traj.queueFull &&
	    emcStatus->task.interpState != EMC_TASK_INTERP::PAUSED) {
	    if (NULL == emcTaskCommand) {
		// need a new command
		emcTaskCommand = interp_list.get();
		// interp_list now has line number associated with this-- get
		// it
		if (NULL != emcTaskCommand) {
		    emcTaskEager = 1;
		    emcStatus->task.currentLine = interp_list.get_line_number();
		    // callLevel is set by emcTaskUpdate() from the executing
		    // move's StateTag; the interpreter's live level at dequeue
		    // time leads motion by the whole read-ahead queue.
		    // and set it for all subsystems which use queued ids
		    emcTrajSetMotionId(emcStatus->task.currentLine);
		    if (emcStatus->motion.traj.queueFull) {
			emcStatus->task.execState =
			    EMC_TASK_EXEC::WAITING_FOR_MOTION_QUEUE;
		    } else {
			emcStatus->task.execState = emcTaskCheckPreconditions(emcTaskCommand.get());
		    }
		}
	    } else {
		// have an outstanding command
		// This is the one emcTaskIssueCommand() call site followed by
		// emcTaskCheckPostconditions(), i.e. the only one whose commands
		// can reach a WAITING_FOR_* state. See issuingQueuedCommand.
		issuingQueuedCommand = true;
		queuedMdiAborted = false;
		const int issue_retval = emcTaskIssueCommand(emcTaskCommand.get());
		issuingQueuedCommand = false;
		if (0 != issue_retval) {
		    emcStatus->task.execState = queuedMdiAborted ?
			EMC_TASK_EXEC::DONE : EMC_TASK_EXEC::ERROR;
		    retval = -1;
		} else {
		    emcStatus->task.execState = emcTaskCheckPostconditions(emcTaskCommand.get());
		    emcTaskEager = 1;
		}
		emcTaskCommand = NULL;	// reset it
	    }
	}
	break;

    case EMC_TASK_EXEC::WAITING_FOR_MOTION_QUEUE:
	STEPPING_CHECK();
	if (!emcStatus->motion.traj.queueFull) {
	    if (NULL != emcTaskCommand) {
		emcStatus->task.execState = emcTaskCheckPreconditions(emcTaskCommand.get());
		emcTaskEager = 1;
	    } else {
		emcStatus->task.execState = EMC_TASK_EXEC::DONE;
		emcTaskEager = 1;
	    }
	}
	break;

    case EMC_TASK_EXEC::WAITING_FOR_MOTION:
	STEPPING_CHECK();
	if (emcStatus->motion.status == RCS_STATUS::ERROR) {
	    // emcOperatorError(0, "error in motion controller");
	    emcStatus->task.execState = EMC_TASK_EXEC::ERROR;
	} else if (emcStatus->motion.status == RCS_STATUS::DONE) {
	    emcStatus->task.execState = EMC_TASK_EXEC::DONE;
	    emcTaskEager = 1;
	}
	break;

    case EMC_TASK_EXEC::WAITING_FOR_IO:
	STEPPING_CHECK();
	if (emcStatus->io.status == RCS_STATUS::ERROR) {
	    // emcOperatorError(0, "error in IO controller");
	    emcStatus->task.execState = EMC_TASK_EXEC::ERROR;
	} else if (emcStatus->io.status == RCS_STATUS::DONE) {
	    emcStatus->task.execState = EMC_TASK_EXEC::DONE;
	    emcTaskEager = 1;
	}
	break;

    case EMC_TASK_EXEC::WAITING_FOR_MOTION_AND_IO:
	STEPPING_CHECK();
	if (emcStatus->motion.status == RCS_STATUS::ERROR) {
	    // emcOperatorError(0, "error in motion controller");
	    emcStatus->task.execState = EMC_TASK_EXEC::ERROR;
	} else if (emcStatus->io.status == RCS_STATUS::ERROR) {
	    // emcOperatorError(0, "error in IO controller");
	    emcStatus->task.execState = EMC_TASK_EXEC::ERROR;
	} else if (emcStatus->motion.status == RCS_STATUS::DONE &&
		   emcStatus->io.status == RCS_STATUS::DONE) {
	    emcStatus->task.execState = EMC_TASK_EXEC::DONE;
	    emcTaskEager = 1;
	}
	break;

    case EMC_TASK_EXEC::WAITING_FOR_SPINDLE_ORIENTED:
	STEPPING_CHECK(); // not sure
	{int state = 0;
		for (int n = 0; n < emcStatus->motion.traj.spindles; n++){
			if (emcStatus->motion.spindle[n].orient_state > state)
				state = emcStatus->motion.spindle[n].orient_state;
		}
	switch (state) {
		case EMCMOT_ORIENT_NONE:
		case EMCMOT_ORIENT_COMPLETE:
			emcStatus->task.execState = EMC_TASK_EXEC::DONE;
			emcStatus->task.delayLeft = 0;
			emcTaskEager = 1;
			log_info("wait for orient complete: nothing to do\n");
			break;

		case EMCMOT_ORIENT_IN_PROGRESS:
			emcStatus->task.delayLeft = taskExecDelayTimeout - etime();
			if (etime() >= taskExecDelayTimeout) {
			emcStatus->task.execState = EMC_TASK_EXEC::ERROR;
			emcStatus->task.delayLeft = 0;
			emcTaskEager = 1;
			emcOperatorError("wait for orient complete: TIMED OUT");
			}
			break;

		case EMCMOT_ORIENT_FAULTED:
			// actually the code in main() should trap this before we get here
			emcStatus->task.execState = EMC_TASK_EXEC::ERROR;
			emcStatus->task.delayLeft = 0;
			emcTaskEager = 1;
			for (int n = 0; n < emcStatus->motion.traj.spindles; n++){
				if (emcStatus->motion.spindle[n].orient_fault)
						emcOperatorError("wait for orient complete: FAULTED code=%d",
						emcStatus->motion.spindle[n].orient_fault);
			}
		}
	}
	break;

    case EMC_TASK_EXEC::WAITING_FOR_KINS_SWITCH:
	{
		if(emcStatus->motion.traj.switchkins_changed)
		{
			emcStatus->motion.traj.switchkins_changed = false;
			emcTaskPlanSynch();
			emcStatus->task.execState = EMC_TASK_EXEC::DONE;
			emcTaskEager = 1;
		}
		break;
	}

    case EMC_TASK_EXEC::WAITING_FOR_HOMING:
	// G28.2 sequencing: wait for the joint home issued in
	// emcTaskIssueCommand to actually run to completion (do_homing() only
	// advances while motion is in FREE, which is why we dipped into it
	// there), then restore the prior trajectory mode. See the
	// homingWaiting block of static state near the top of this file.
	STEPPING_CHECK();
	{
	    bool any_homing = false;
	    bool all_target_homed = true;    // success criterion
	    int lo = (homingWaitJoint < 0) ? 0 : homingWaitJoint;
	    int hi = (homingWaitJoint < 0) ? (emcStatus->motion.traj.joints - 1) : homingWaitJoint;
	    for (int j = lo; j <= hi; j++) {
		if (emcStatus->motion.joint[j].homing) {
		    any_homing = true;
		}
		if (!emcStatus->motion.joint[j].homed) {
		    all_target_homed = false;
		}
	    }

	    bool success;
	    // "Is homing still running?" must come from motion's aggregate
	    // homing_active, not from OR-ing the per-joint .homing flags. On a
	    // machine that homes in several HOME_SEQUENCE groups the sequence
	    // machine finishes one group and can spend a cycle or more before
	    // the next group raises .homing, so there is a window in which
	    // every joint reads .homing == false while the machine is still
	    // homing. Task samples far coarser than the servo cycle, so it can
	    // land in that window, conclude homing stopped, and score a
	    // perfectly good home-all as "did not complete". motion/homing.c
	    // documents the same deassertion lag in its own words ("The homing
	    // status variable turns false before homing_active state turns
	    // false") and guards against it internally for the same reason.
	    //
	    // Single-joint Pn and single-sequence machines never hit the gap,
	    // which is why this only shows up on a multi-sequence home-all.
	    // The per-joint OR is kept as a belt-and-braces term: it can only
	    // extend the "still running" window, never shorten it.
	    const bool homing_running = emcStatus->motion.homing_active || any_homing;
	    if (homing_running) {
		homingStarted = true;
		break; // still running; no timeout once started (see HOMING_START_TIMEOUT comment)
	    }
	    // A short run (homing in place takes a few servo cycles) can start
	    // and end between two of task's status reads. On a re-home the
	    // joints read homed before and after it, so only motion's run
	    // counter shows that it happened.
	    if (emcStatus->motion.homing_runs != homingRunsAtIssue) {
		homingStarted = true;
	    }
	    if (!homingStarted) {
		// Never observed homing go active: motion silently rejected
		// it (a guard like "must be in joint mode", or
		// motion.homing-inhibit, reports an operator error but does
		// not fail the NML command -- see emcJointHome's caller),
		// or this is the same task cycle it was issued in. Give it
		// HOMING_START_TIMEOUT before concluding it was rejected.
		if (etime() - homingIssueTime < HOMING_START_TIMEOUT) {
		    break;
		}
		emcOperatorError("G28.2 home did not start -- check machine mode, "
				  "motion.homing-inhibit, and whether a homing "
				  "cycle is already in progress");
		emcStatus->task.execState = EMC_TASK_EXEC::ERROR;
		emcTaskEager = 1;
		homingWaiting = false;
		// Nothing physically moved, so it's safe to restore the
		// mode immediately instead of leaving the machine parked
		// in FREE.
		if (homingPriorMode != EMC_TRAJ_MODE::FREE) {
		    emcTrajSetMode(homingPriorMode);
		}
		break;
	    }
	    // It ran and has now stopped; did it reach the expected end state?
	    success = all_target_homed;

	    homingWaiting = false;
	    emcTaskEager = 1;

	    // Is it legal to hand the machine back to the coordinated mode it
	    // was in before the FREE dip? Motion refuses to (re-)enter TELEOP
	    // or COORD on non-identity kinematics unless *every* joint is
	    // homed -- switch_to_teleop_mode() (motion.c) and the EMCMOT_COORD
	    // case (command.c) both gate on
	    // "kinType != KINEMATICS_IDENTITY && !get_allhomed()".
	    //
	    // Restoring unconditionally means motion rejects the request, task
	    // still reports DONE, and the machine is stranded in FREE with the
	    // GUI's mode controls greyed out -- recoverable only by cycling the
	    // controller (PR #4172: Sigma1912's "g28.3 p0" on a gantry gave
	    // "all joints must be homed before going into coordinated mode",
	    // then needed F2). Mirror motion's own condition here and abort
	    // cleanly instead of wedging.
	    //
	    // With G28.3 gone from this PR the only command that reaches here
	    // is a home, which ends with its joints referenced, so on
	    // non-identity kinematics -- where a coordinated prior mode already
	    // implies the machine was fully homed -- this gate now guards a
	    // state no G-code can produce. It is kept because the alternative
	    // failure is silent: motion defers the COORD/TELEOP transition to
	    // its controller cycle, so a refused restore leaves no trace task
	    // could notice, and the operator gets a dead UI with no message.
	    //
	    // Mirroring the condition rather than issuing the restore and
	    // checking whether it took is deliberate: the COORD/TELEOP
	    // transition is deferred to the controller cycle (see
	    // "defer transition to controller cycle" in command.c), so an
	    // immediate read-back would race exactly the way the old
	    // .homing-based completion test did.
	    //
	    // Read the kinematics type from status, not from this file's
	    // static emcmotConfig: that copy is filled in once just before
	    // the main loop and never refreshed, while taskintf.cc re-reads
	    // the motion config whenever config_num changes and republishes
	    // it as traj.kinematics_type. The two agree today -- kinType is
	    // written exactly once, in init_comm_buffers() (motion.c), and a
	    // runtime switchkins change does not alter it (switchkins answers
	    // KINEMATICS_BOTH for every selectable type) -- so this is a
	    // matter of reading the copy that is maintained, not of avoiding
	    // a divergence that exists now.
	    const bool restore_ok = (homingPriorMode == EMC_TRAJ_MODE::FREE)
				 || (emcStatus->motion.traj.kinematics_type
					 == KINEMATICS_IDENTITY)
				 || all_homed();

	    if (success && !restore_ok) {
		// The command itself did what was asked, but it left the
		// machine partially referenced and motion will not take
		// TELEOP/COORD back in that state. Stay in FREE and fail the
		// program rather than report DONE and strand the operator.
		emcOperatorError(_("G28.2 home succeeded but left the machine not "
				    "fully homed -- staying in joint mode, as "
				    "non-identity kinematics cannot re-enter "
				    "coordinated motion until every joint is homed"));
		emcStatus->task.execState = EMC_TASK_EXEC::ERROR;
	    } else if (success) {
		emcStatus->task.execState = EMC_TASK_EXEC::DONE;
		if (homingPriorMode != EMC_TRAJ_MODE::FREE) {
		    emcTrajSetMode(homingPriorMode);
		}
	    } else {
		// Homing stopped without reaching the target state (aborted,
		// faulted, ESTOP mid-cycle, ...) -- abort the program rather
		// than let it continue unreferenced. Deliberately NOT restored to
		// homingPriorMode here: an unhomed/partially-homed machine may
		// not legally re-enter TELEOP/COORD, and FREE is the safe
		// state to leave it in for an operator to intervene from.
		emcOperatorError("G28.2 home did not complete for joint %s",
				  homingWaitJoint < 0 ? "ALL" : "requested");
		emcStatus->task.execState = EMC_TASK_EXEC::ERROR;
	    }
	}
	break;

    case EMC_TASK_EXEC::WAITING_FOR_DELAY:
	STEPPING_CHECK();
	// check if delay has passed
	emcStatus->task.delayLeft = taskExecDelayTimeout - etime();
	if (etime() >= taskExecDelayTimeout) {
	    emcStatus->task.execState = EMC_TASK_EXEC::DONE;
	    emcStatus->task.delayLeft = 0;
	    if (emcStatus->task.input_timeout != 0)
		emcStatus->task.input_timeout = 1; // timeout occurred
	    emcTaskEager = 1;
	}
	// delay can be also be because we wait for an input
	// if the index is set (not -1)
	if (emcAuxInputWaitIndex >= 0) {
	    switch (emcAuxInputWaitType) {
		case WAIT_MODE_HIGH:
		    if (emcStatus->motion.synch_di[emcAuxInputWaitIndex] != 0) {
			emcStatus->task.input_timeout = 0; // clear timeout flag
			emcAuxInputWaitIndex = -1;
			emcStatus->task.execState = EMC_TASK_EXEC::DONE;
			emcStatus->task.delayLeft = 0;
		    }
		    break;

    		case WAIT_MODE_RISE:
		    if (emcStatus->motion.synch_di[emcAuxInputWaitIndex] == 0) {
			emcAuxInputWaitType = WAIT_MODE_HIGH;
		    }
		    break;

		case WAIT_MODE_LOW:
		    if (emcStatus->motion.synch_di[emcAuxInputWaitIndex] == 0) {
			emcStatus->task.input_timeout = 0; // clear timeout flag
			emcAuxInputWaitIndex = -1;
			emcStatus->task.execState = EMC_TASK_EXEC::DONE;
			emcStatus->task.delayLeft = 0;
		    }
		    break;

		case WAIT_MODE_FALL: //FIXME: implement different fall mode if needed
		    if (emcStatus->motion.synch_di[emcAuxInputWaitIndex] != 0) {
			emcAuxInputWaitType = WAIT_MODE_LOW;
		    }
		    break;

		case WAIT_MODE_IMMEDIATE:
		    emcStatus->task.input_timeout = 0; // clear timeout flag
		    emcAuxInputWaitIndex = -1;
		    emcStatus->task.execState = EMC_TASK_EXEC::DONE;
		    emcStatus->task.delayLeft = 0;
		    break;

		default:
		    emcOperatorError("Unknown Wait Mode");
	    }
	}
	break;

    case EMC_TASK_EXEC::WAITING_FOR_SYSTEM_CMD:
	STEPPING_CHECK();

	// if we got here without a system command pending, say we're done
	if (0 == emcSystemCmdPid) {
	    emcStatus->task.execState = EMC_TASK_EXEC::DONE;
	    break;
	}
	// check the status of the system command
	pid = waitpid(emcSystemCmdPid, &status, WNOHANG);

	if (0 == pid) {
	    // child is still executing
	    break;
	}

	if (-1 == pid) {
	    // execution error
	    log_debug(EMC_DEBUG_TASK_ISSUE, "emcSystemCmd: error waiting for {}\n",
	                                   emcSystemCmdPid);
	    emcSystemCmdPid = 0;
	    emcStatus->task.execState = EMC_TASK_EXEC::ERROR;
	    break;
	}

	if (emcSystemCmdPid != pid) {
	    // somehow some other child finished, which is a coding error
	    log_debug(EMC_DEBUG_TASK_ISSUE, "emcSystemCmd: error waiting for system command {}, we got {}\n",
	                              emcSystemCmdPid, pid);
	    emcSystemCmdPid = 0;
	    emcStatus->task.execState = EMC_TASK_EXEC::ERROR;
	    break;
	}
	// else child has finished
	if (WIFEXITED(status)) {
	    if (0 == WEXITSTATUS(status)) {
		// child exited normally
		emcSystemCmdPid = 0;
		emcStatus->task.execState = EMC_TASK_EXEC::DONE;
		emcTaskEager = 1;
	    } else {
		// child exited with non-zero status
		log_debug(EMC_DEBUG_TASK_ISSUE, "emcSystemCmd: system command {} exited abnormally with value {}\n",
		                          emcSystemCmdPid, WEXITSTATUS(status));
		emcSystemCmdPid = 0;
		emcStatus->task.execState = EMC_TASK_EXEC::ERROR;
	    }
	} else if (WIFSIGNALED(status)) {
	    // child exited with an uncaught signal
	    log_debug(EMC_DEBUG_TASK_ISSUE, "system command {} terminated with signal {}\n",
	                                   emcSystemCmdPid, WTERMSIG(status));
	    emcSystemCmdPid = 0;
	    emcStatus->task.execState = EMC_TASK_EXEC::ERROR;
	} else if (WIFSTOPPED(status)) {
	    // child is currently being traced, so keep waiting
	} else {
	    // some other status, we'll call this an error
	    emcSystemCmdPid = 0;
	    emcStatus->task.execState = EMC_TASK_EXEC::ERROR;
	}
	break;

    default:
	// coding error
	if (emc_debug & EMC_DEBUG_TASK_ISSUE) {
	    log_error("invalid execState");
	}
	retval = -1;
	break;
    }
    return retval;
}

// called to allocate and init resources
static int emctask_startup()
{
    std::chrono::seconds end;
    int good;

constexpr auto RETRY_TIME = 10s;     // wait for subsystems to come up
    constexpr auto RETRY_INTERVAL = 1s;  // between wait tries for a subsystem

    // get the NML command buffer
    end = RETRY_TIME;
    good = 0;
    do {
	if (NULL != emcCommandBuffer) {
	    delete emcCommandBuffer;
	}
	emcCommandBuffer =
	    new RCS_CMD_CHANNEL(emcFormat, "emcCommand", "emc",
				emc_nmlfile);
	if (emcCommandBuffer->valid()) {
	    good = 1;
	    break;
	}
	esleep(RETRY_INTERVAL);
	end -= RETRY_INTERVAL;
	if (done) {
	    emctask_shutdown();
	    exit(1);
	}
    } while (end > 0s);

    if (!good) {
	log_error("can't get emcCommand buffer\n");
	return -1;
    }
    // get our command data structure
    emcCommand = emcCommandBuffer->get_address();

    // get the NML status buffer
    end = RETRY_TIME;
    good = 0;
    do {
	if (NULL != emcStatusBuffer) {
	    delete emcStatusBuffer;
	}
	emcStatusBuffer =
	    new RCS_STAT_CHANNEL(emcFormat, "emcStatus", "emc",
				 emc_nmlfile);
	if (emcStatusBuffer->valid()) {
	    good = 1;
	    break;
	}
	esleep(RETRY_INTERVAL);
	end -= RETRY_INTERVAL;
	if (done) {
	    emctask_shutdown();
	    exit(1);
	}
    } while (end > 0s);

    if (!good) {
	log_error("can't get emcStatus buffer\n");
	return -1;
    }

    // get the NML error buffer
    end = RETRY_TIME;
    good = 0;
    do {
	if (NULL != emcErrorBuffer) {
	    delete emcErrorBuffer;
	}
	emcErrorBuffer =
	    new NML(nmlErrorFormat, "emcError", "emc", emc_nmlfile);
	if (emcErrorBuffer->valid()) {
	    good = 1;
	    break;
	}
	esleep(RETRY_INTERVAL);
	end -= RETRY_INTERVAL;
	if (done) {
	    emctask_shutdown();
	    exit(1);
	}
    } while (end > 0s);

    if (!good) {
	log_error("can't get emcError buffer\n");
	return -1;
    }
    // get the timer
    if (!emcTaskNoDelay) {
	timer = new linuxcnc::CyclicTimer(emc_task_cycle_time);
    }
    // initialize the subsystems

    // IO first
    if (emcIoInit() != 0) {
        log_error("can't initialize IO\n");
        return -1;
    }

    if (ini_hal_init(joints)) {
        log_error("{}: ini_hal_init failed\n", __PRETTY_FUNCTION__);
        return -1;
    }

    // initialize motion
    end = RETRY_TIME;
    good = 0;
    do {
	if (0 == emcMotionInit()) {
	    good = 1;
	    break;
	}
	esleep(RETRY_INTERVAL);
	end -= RETRY_INTERVAL;
	if (done) {
	    emctask_shutdown();
	    exit(1);
	}
    } while (end > 0s);
    if (!good) {
	log_error("can't initialize motion\n");
	return -1;
    }

	if (ini_hal_init_pins(joints)) {
        log_error("{}: ini_hal_init_pins failed\n", __PRETTY_FUNCTION__);
        return -1;
    }

    end = RETRY_TIME;
    good = 0;
    do {
	if (0 == emcMotionUpdate(&emcStatus->motion)) {
	    good = 1;
	    break;
	}
	esleep(RETRY_INTERVAL);
	end -= RETRY_INTERVAL;
	if (done) {
	    emctask_shutdown();
	    exit(1);
	}
    } while (end > 0s);
    if (!good) {
	log_error("can't read motion status\n");
	return -1;
    }
    // now the interpreter

    if (0 != emcTaskPlanInit()) {
	log_error("can't initialize interpreter\n");
	return -1;
    }

    if (done ) {
	emctask_shutdown();
	exit(1);
    }

    // now task
    if (0 != emcTaskInit()) {
	log_error("can't initialize task\n");
	return -1;
    }
    emcTaskUpdate(&emcStatus->task);

    return 0;
}

// called to deallocate resources
static int emctask_shutdown(void)
{
    // shut down the subsystems
    if (NULL != emcStatus) {
	emcTaskHalt();
	emcTaskPlanExit();
	emcMotionHalt();
    }
    // delete the timer
    if (NULL != timer) {
	delete timer;
	timer = NULL;
    }
    // delete the NML channels

    if (NULL != emcErrorBuffer) {
	delete emcErrorBuffer;
	emcErrorBuffer = NULL;
    }

    if (NULL != emcStatusBuffer) {
	delete emcStatusBuffer;
	emcStatusBuffer = NULL;
	emcStatus = NULL;
    }

    if (NULL != emcCommandBuffer) {
	delete emcCommandBuffer;
	emcCommandBuffer = NULL;
	emcCommand = NULL;
    }

    if (NULL != emcStatus) {
	delete emcStatus;
	emcStatus = NULL;
    }

    // releases iocontrol.0
    delete task_methods;
    task_methods = NULL;
    return 0;
}

static int iniLoad(const char *filename)
{
    IniFile inifile(filename);

    if (!inifile) {
        return -1;
    }

    // FIXME: range limit [KINS]JOINTS
    joints = inifile.findSIntV("JOINTS", "KINS", 0);

    // EMC debugging flags
    emc_debug = inifile.findUIntV("DEBUG", "EMC", 0);

    if (emc_debug & EMC_DEBUG_CONFIG) {
        std::string version = inifile.findStringV("VERSION", "EMC", "<unknown>");
        std::string machine = inifile.findStringV("MACHINE", "EMC", "<unknown>");
        extern char *program_invocation_short_name;
        log_info(
            "{} ({}) task: machine '{}'  version '{}'\n",
            program_invocation_short_name, getpid(), machine, version
            );
    }

    if (auto inistring = inifile.findString("NML_FILE", "EMC")) {
	// copy to global
	rtapi_strxcpy(emc_nmlfile, inistring->c_str());
    } // else not found, use default

    if (auto inival = inifile.findSInt("INTERP_MAX_LEN", "TASK")) {
        if (*inival > 0) {
            emc_task_interp_max_len = *inival;
        }
    }

    if (auto inistring = inifile.findString("RS274NGC_STARTUP_CODE", "RS274NGC")) {
	// copy to global
	rtapi_strxcpy(rs274ngc_startup_code, inistring->c_str());
    }

    emcTaskNoDelay = 0;
    if (auto inival = inifile.findReal("CYCLE_TIME", "TASK")) {
        emc_task_cycle_time = *inival;
        if (*inival <= 0.0) {
            emcTaskNoDelay = 1;
        }
    } else {
        // not found, using default
        log_info("[TASK] CYCLE_TIME not found in {}; using default {}\n", filename, emc_task_cycle_time);
    }

    no_force_homing = inifile.findBoolV("NO_FORCE_HOMING", "TRAJ", false);

    // configurable template for iocontrol reason display
    if (auto inistring = inifile.findString("IO_ERROR", "TASK")) {
	io_error = strdup(inistring->c_str());
    }

    // max number of queued MDI commands
    if (auto inival = inifile.findSInt("MDI_QUEUED_COMMANDS", "TASK")) {
        max_mdi_queued_commands = *inival;
    }

    return 0;
}

/*
  syntax: a.out {-d -ini <INI file>} {-nml <nml file>} {-shm <key>}
  */
int main(int argc, char *argv[])
{
    int taskPlanError = 0;
    int taskExecuteError = 0;
    // the current command has reported DONE (or there is none yet), so a
    // later error is not its own
    int taskCommandDone = 1;
    double startTime, endTime, deltaTime;
    double first_start_time;
    int num_latency_warnings = 0;
    int latency_excursion_factor = 10;  // if latency is worse than (factor * expected), it's an excursion
    double minTime, maxTime;

    bindtextdomain("linuxcnc", EMC2_PO_DIR);
    setlocale(LC_MESSAGES,"");
    setlocale(LC_CTYPE,"");
    textdomain("linuxcnc");

    // loop until done
    done = 0;
    // trap ^C
    signal(SIGINT, emctask_quit);
    // and SIGTERM (used by runscript to shut down)
    signal(SIGTERM, emctask_quit);

    // create a backtrace on stderr
    signal(SIGSEGV, backtrace);
    signal(SIGFPE, backtrace);
    signal(SIGUSR1, backtrace);

    // set print destination to stdout, for console apps

    // process command line args
    if (0 != emcGetArgs(argc, argv)) {
	log_error("error in argument list\n");
	exit(1);
    }

    if (done) {
	emctask_shutdown();
	exit(1);
    }
    // get configuration information
    iniLoad(emc_inifile);

    if (done) {
	emctask_shutdown();
	exit(1);
    }

    // create EMC2_TMP_DIR if it's not existing, yet
    struct stat s;
    if (stat(EMC2_TMP_DIR, &s) != 0) {
        if(mkdir(EMC2_TMP_DIR, 0700) != 0) {
		log_error("mkdir({}): {}", EMC2_TMP_DIR, strerror(errno));
		emctask_shutdown();
		exit(1);
	}
    }

    // get our status data structure
    emcStatus = new EMC_STAT;

    // instantiate task methods object, too
	if (emcTaskOnce(emc_inifile, emcStatus->io)) {
		log_error("can't initialize task object / HAL\n");
		emctask_shutdown();
		exit(1);
	}
    rtapi_strxcpy(emcStatus->task.ini_filename, emc_inifile);
    if (task_methods == NULL) {
	log_error("can't initialize Task methods\n");
	emctask_shutdown();
	exit(1);
    }

    // initialize everything
    if (0 != emctask_startup()) {
	emctask_shutdown();
	exit(1);
    }
    // set the default startup modes
    emcMotionAbort();
    for (int s = 0; s < emcStatus->motion.traj.spindles; s++) emcSpindleAbort(s);
    emcAuxEstopOn();
    emcTrajDisable();
    emcIoAbort(EMC_ABORT::TASK_STATE_ESTOP);
    emcJointUnhome(-2);

    emcTrajSetMode(EMC_TRAJ_MODE::FREE);

    // reflect the initial value of EMC_DEBUG in emcStatus->debug
    emcStatus->debug = emc_debug;

    startTime = etime();	// set start time before entering loop;
    first_start_time = startTime;
    endTime = startTime;
    // it will be set at end of loop from now on
    minTime = DBL_MAX;		// set to value that can never be exceeded
    maxTime = 0.0;		// set to value that can never be underset

    if (0 != usrmotReadEmcmotConfig(&emcmotConfig)) {
        log_info("{} failed usrmotReadEmcmotconfig()\n",__FILE__);
    }
    while (!done) {
        static int gave_soft_limit_message = 0;
        static int prev_traj_enabled = 0;
        task_beat++;  // Task's heartbeat

        check_ini_hal_items(emcStatus->motion.traj.joints);
	// read command
        if (0 != emcCommandBuffer->read()) {
            // got a new command, so clear out errors
            taskPlanError = 0;
            taskExecuteError = 0;
            taskCommandDone = 0;
        }
        // run control cycle
	if (0 != emcTaskPlan()) {
	    taskPlanError = 1;
	}
	if (0 != emcTaskExecute()) {
	    taskExecuteError = 1;
	}
	emcAbortCleanupCheck();
	// update subordinate status

	emcMotionUpdate(&emcStatus->motion);
	// On a motion enabled -> disabled edge (limit switch, amp fault,
	// following error, etc.) unhome joints marked VOLATILE_HOME. The estop
	// and machine-off paths already do their own unhome; this catches the
	// remaining drive-disable causes that don't flip task state.
	if (prev_traj_enabled && !emcStatus->motion.traj.enabled) {
	    emcJointUnhome(-2); // only those joints which are volatile_home
	}
	prev_traj_enabled = emcStatus->motion.traj.enabled;
	// synchronize subordinate states
	if (emcStatus->io.aux.estop) {
	    if (emcStatus->motion.traj.enabled) {
		emcTrajDisable();
		emcTaskAbort();
		emcIoAbort(EMC_ABORT::AUX_ESTOP);
		for (int s = 0; s < emcStatus->motion.traj.spindles; s++) emcSpindleAbort(s);
		emcJointUnhome(-2); // only those joints which are volatile_home
		mdi_execute_abort();
		emcAbortCleanup(EMC_ABORT::AUX_ESTOP);
		emcTaskPlanSynch();
	    }
	    if (emcStatus->io.coolant.mist) {
		emcCoolantMistOff();
	    }
	    if (emcStatus->io.coolant.flood) {
		emcCoolantFloodOff();
	    }
	    for (int n = 0; n < emcStatus->motion.traj.spindles; n++){
	    	if (emcStatus->motion.spindle[n].enabled) {
	    		emcSpindleOff(n);
	    	}
	    }
	}

	// toolchanger indicated fault code > 0
	if ((emcStatus->io.status == RCS_STATUS::ERROR) &&
	    emcStatus->io.fault) {
	    static int reported = -1;
	    if (emcStatus->io.reason > 0) {
		if (reported ^ emcStatus->io.fault) {
		    log_info("M6: toolchanger soft fault={}, reason={}\n",
		            emcStatus->io.fault, emcStatus->io.reason);
		    reported = emcStatus->io.fault;
		}
		emcStatus->io.status = RCS_STATUS::DONE; // let program continue
	    } else {
		log_info("M6: toolchanger hard fault, reason={}\n",
		        emcStatus->io.reason);
		// abort since io.status is RCS_STATUS::ERROR
	    }

	}

        if (!emcStatus->motion.on_soft_limit) {gave_soft_limit_message = 0;}

	// check for subordinate errors, and halt task if so
        if (   emcStatus->motion.status == RCS_STATUS::ERROR
            && emcStatus->motion.on_soft_limit) {
           if (!gave_soft_limit_message) {
                emcOperatorError("On Soft Limit");
                // if gui does not provide a means to switch to joint mode
                // the  machine may be stuck (a misconfiguration)
                if (emcmotConfig.kinType == KINEMATICS_IDENTITY) {
                    emcOperatorError("Identity kinematics are MISCONFIGURED");
                }
                gave_soft_limit_message = 1;
           }
        } else if (emcStatus->motion.status == RCS_STATUS::ERROR ||
	    ((emcStatus->io.status == RCS_STATUS::ERROR) &&
	     (emcStatus->io.reason <= 0))) {
	    /*! \todo FIXME-- duplicate code for abort,
	      also in emcTaskExecute()
	      and in emcTaskIssueCommand() */

	    if (emcStatus->io.status == RCS_STATUS::ERROR) {
		// this is an aborted M6.
		log_debug(EMC_DEBUG_RCS, "io.status=RCS_STATUS::ERROR, fault={} reason={}\n",
		                        emcStatus->io.fault, emcStatus->io.reason);
		if (emcStatus->io.reason < 0) {
		    emcOperatorError(io_error, emcStatus->io.reason);
		}
	    }
	    // motion already should have reported this condition (and set RCS_STATUS::ERROR?)
	    // an M19 orient failed to complete within timeout
	    // if ((emcStatus->motion.status == RCS_STATUS::ERROR) &&
	    // 	(emcStatus->motion.spindle.orient_state == EMCMOT_ORIENT_FAULTED) &&
	    // 	(emcStatus->motion.spindle.orient_fault != 0)) {
	    // 	emcOperatorError("wait for orient complete timed out");
	    // }

            // abort everything
            emcTaskAbort();
            emcIoAbort(EMC_ABORT::MOTION_OR_IO_RCS_ERROR);
            for (int s = 0; s < emcStatus->motion.traj.spindles; s++) emcSpindleAbort(s);;
	    mdi_execute_abort();
	    // without emcTaskPlanClose(), a new run command resumes at
	    // aborted line-- feature that may be considered later
	    {
		int was_open = taskplanopen;
		emcTaskPlanClose();
                emcTaskPlanReset();  // Flush any unflushed segments
		if (emc_debug & EMC_DEBUG_INTERP && was_open) {
		    log_info("emcTaskPlanClose() called at {}:{}\n",
		            __FILE__, __LINE__);
		}
	    }

	    // clear out the pending command
	    emcTaskCommand = NULL;
	    interp_list.clear();
	    emcStatus->task.currentLine = 0;

	    emcAbortCleanup(EMC_ABORT::MOTION_OR_IO_RCS_ERROR);

	    // clear out the interpreter state
	    emcStatus->task.interpState = EMC_TASK_INTERP::IDLE;
	    emcStatus->task.execState = EMC_TASK_EXEC::DONE;
		emcStatus->motion.traj.single_stepping = 0;
	    stepping = 0;
	    steppingWait = 0;

	    // now queue up command to resynch interpreter
	    emcTaskQueueTaskPlanSynchCmd();
	}

	// update task-specific status
	emcTaskUpdate(&emcStatus->task);

	// handle RCS_STAT_MSG base class members explicitly, since this
	// is not an NML_MODULE and they won't be set automatically

	// do task
	emcStatus->task.command_type = emcCommand->_type;
	emcStatus->task.echo_serial_number = emcCommand->serial_number;

	// do top level
	emcStatus->command_type = emcCommand->_type;
	emcStatus->echo_serial_number = emcCommand->serial_number;

        if (taskPlanError || taskExecuteError ||
            emcStatus->task.execState == EMC_TASK_EXEC::ERROR ||
            emcStatus->motion.status == RCS_STATUS::ERROR ||
            emcStatus->io.status == RCS_STATUS::ERROR) {
            emcStatus->status = RCS_STATUS::ERROR;
            emcStatus->task.status = RCS_STATUS::ERROR;
            // a motion or IO error shows here for one cycle only, as the abort
            // above clears it; keep which command failed for a UI that polls later
            if (!taskCommandDone) {
                emcStatus->task.failedSerial = emcCommand->serial_number;
            }
        } else if (!taskPlanError && !taskExecuteError &&
                   emcStatus->task.execState == EMC_TASK_EXEC::DONE &&
                   emcStatus->motion.status == RCS_STATUS::DONE &&
                   emcStatus->io.status == RCS_STATUS::DONE &&
                   mdi_execute_queue.len() == 0 &&
                   interp_list.len() == 0 &&
                   emcTaskCommand == NULL &&
                   emcStatus->task.interpState == EMC_TASK_INTERP::IDLE) {
            emcStatus->status = RCS_STATUS::DONE;
            emcStatus->task.status = RCS_STATUS::DONE;
            taskCommandDone = 1;
        } else {
            emcStatus->status = RCS_STATUS::EXEC;
            emcStatus->task.status = RCS_STATUS::EXEC;
        }

	// write it
	// since emcStatus was passed to the WM init functions, it
	// will be updated in the _update() functions above. There's
	// no need to call the individual functions on all WM items.
	emcStatusBuffer->write(emcStatus);

	// wait on timer cycle, if specified, or calculate actual
	// interval if INI file says to run full out via
	// [TASK] CYCLE_TIME <= 0.0d
	// emcTaskEager = 0;
        endTime = etime();
        deltaTime = endTime - startTime;
        if (deltaTime < minTime)
            minTime = deltaTime;
        else if (deltaTime > maxTime)
            maxTime = deltaTime;
        startTime = endTime;
        if (!getenv( (char*)"QUIET_TASK") ) {
            if (deltaTime > (latency_excursion_factor * emc_task_cycle_time)) {
                if (num_latency_warnings < 10) {
                    log_info("task: main loop took {:.6f} seconds\n", deltaTime);
                }
                num_latency_warnings ++;
            }
        }

	if ((emcTaskNoDelay) || (emcTaskEager)) {
	    emcTaskEager = 0;
	} else {
	    timer->wait();
	}
	task_methods->run();
    }
    // end of while (! done)

    log_info(
        "task: {} cycles, min={:.6f}, max={:.6f}, avg={:.6f}, {} latency excursions (> {}x expected cycle time of {:.6f}s)\n",
        task_beat,
        minTime,
        maxTime,
        task_beat ? (endTime - first_start_time) / task_beat : -1.0,
        num_latency_warnings,
        latency_excursion_factor,
        emc_task_cycle_time
        );

    // clean up everything
    emctask_shutdown();

    // and leave
    exit(0);
}
