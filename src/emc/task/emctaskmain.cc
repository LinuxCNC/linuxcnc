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
#include <libintl.h>
#include <locale.h>
#include <deque>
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
#include "taskhal.hh"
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

// commands generated inside Task (not received over NML), handed to
// emcTaskPlan() one per cycle on cycles without a new NML command
static std::deque<std::unique_ptr<NMLmsg>> internal_command_queue;

int emcTaskQueueInternalCommand(std::unique_ptr<NMLmsg> &&cmd)
{
    if (!cmd) {
	return -1;
    }
    internal_command_queue.push_back(std::move(cmd));
    return 0;
}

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
// (taskRun is untouched) -- same principle as multichannel-DESIGN.txt's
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
// the wait commandWaits() names -- so only the queued path can ever reach
// EMC_TASK_EXEC::WAITING_FOR_HOMING to undo the FREE-mode dip and restore the
// previous trajectory mode. Dipping on an immediate command would therefore
// strand the machine in FREE for good. Gate the sequencing on this flag so
// an immediate home keeps its original pass-through behaviour.
static bool issuingQueuedCommand = false;

// Set when a queued MDI failed in the interpreter: that failure has aborted
// and cleaned up already, so emcTaskExecute() must not abort a second time,
// which would drop the MDI sent after it and run ON_ABORT_COMMAND twice.
static bool queuedMdiAborted = false;

static int emcAuxInputWaitType = 0;
static int emcAuxInputWaitIndex = -1;


// commands we compose here
static EMC_TASK_PLAN_RUN taskPlanRunCmd;	// 16-Aug-1999 FMP
//static EMC_TASK_PLAN_INIT taskPlanInitCmd;
//static EMC_TASK_PLAN_SYNCH taskPlanSynchCmd;
extern void emcTaskQueueTaskPlanSynchCmd();

static EMC_TASK_INTERP interpResumeState = EMC_TASK_INTERP::IDLE;
static int programStartLine = 0;	// which line to run program from
// RUN FROM LINE (issue #246): 1 from an AUTO_RUN with a start line until the
// skip ends. While it is set, nothing a skipped line produces -- at any call
// level -- may leave interp_list: a queue-busting wait inside a remap or
// subroutine used to send the queued commands to the machine before the skip
// discarded them, so skipped code half-executed. Read by the interpreter as
// #<_task_skipping> so a remap can skip its own side effects.
extern int _task_skipping;	// defined in the interpreter library

static void skip_end(void)
{
    if (!_task_skipping) return;
    _task_skipping = 0;
    programStartLine = 0;
}

static void skip_reset(void)
{
    _task_skipping = 0;
}

// Discard what a skipped line queued: report operator messages (as the skip
// always did), then clear.
static void skip_discard(void)
{
    while (interp_list.len() > 0) {
        auto cmd = interp_list.get();
        if (!cmd) break;
        switch (cmd->_type) {
        case EMC_OPERATOR_ERROR_TYPE:
            emcOperatorError("%s", static_cast<EMC_OPERATOR_ERROR *>(cmd.get())->error);
            break;
        default:
            break;
        }
    }
    interp_list.clear();
}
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
    int skipYield = 0;		// a wait was met while skipping: stop reading this cycle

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
                        readRetval = canon_refusal(readRetval, _task_skipping);
			/*! \todo MGS FIXME
			   This if() actually evaluates to if (readRetval != INTERP_OK)...
			   *** Need to look at all calls to things that return INTERP_xxx values! ***
			   MGS */
			if (readRetval > INTERP_MIN_ERROR) {
			    // Bad line: read no further, let the good lines
			    // already queued run, then abort (readahead_waiting).
			    // So do the moves canon holds back. In a run from
			    // line all of them are of skipped lines: drop them.
			    if (programStartLine != 0) {
				emcCanonDropHeld();
				interp_list.clear();
			    } else {
				FINISH();
			    }
			    interp_error_pending = true;
			    emcStatus->task.interpState =
				EMC_TASK_INTERP::WAITING;
			} else if (readRetval == INTERP_ENDFILE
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
			    // RUN FROM LINE: the skip ends before the first
			    // main-program line at or after the start line runs --
			    // also when the line before it never ran at level 0
			    // (start line 1, a %-headed file).
			    if (_task_skipping && programStartLine > 0
				    && emcTaskPlanLevel() == 0
				    && emcStatus->task.readLine >= programStartLine) {
				CANON_UPDATE_END_POINT(emcStatus->motion.traj.actualPosition.tran.x,
						       emcStatus->motion.traj.actualPosition.tran.y,
						       emcStatus->motion.traj.actualPosition.tran.z,
						       emcStatus->motion.traj.actualPosition.a,
						       emcStatus->motion.traj.actualPosition.b,
						       emcStatus->motion.traj.actualPosition.c,
						       emcStatus->motion.traj.actualPosition.u,
						       emcStatus->motion.traj.actualPosition.v,
						       emcStatus->motion.traj.actualPosition.w);
				emcTaskPlanSynch();
				skip_end();
			    }
			    // and execute it
			    emcCanonLineStart();
			    execRetval = emcTaskPlanExecute(NULL);
                            execRetval = canon_refusal(execRetval, _task_skipping);
			    // line number may need update after
			    // returns from subprograms in external
			    // files
			    emcStatus->task.readLine = emcTaskPlanLine();
			    if (execRetval > INTERP_MIN_ERROR) {
				// Same as a read error: drop whatever the bad
				// line itself queued, keep the good lines before
				// it, and abort once they have run.
				emcCanonLineFailed();
				interp_error_pending = true;
				emcStatus->task.interpState =
				    EMC_TASK_INTERP::WAITING;
			    } else if (execRetval == -1
				    || execRetval == INTERP_EXIT ) {
				emcStatus->task.interpState =
				    EMC_TASK_INTERP::WAITING;
			    } else if (execRetval == INTERP_EXECUTE_FINISH && _task_skipping) {
				// RUN FROM LINE: a wait inside skipped code must not send
				// the skipped commands to the machine. Discard below, do
				// not wait, re-read nothing; one wait per task cycle.
				emcStatus->task.input_timeout = 0;
				skipYield = 1;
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
			    if (_task_skipping) {
				// RUN FROM LINE: every block executed while skipping,
				// at any call level, is discarded before anything can
				// send it (formerly: only main-program lines, after the
				// whole line -- remap/subroutine bodies leaked out at
				// their waits). Operator messages are still shown.
				skip_discard();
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
                                    skip_end();
                                }
			    }

                            if (count++ < emc_task_interp_max_len
                                    && !skipYield
                                    && emcStatus->task.interpState == EMC_TASK_INTERP::READING
                                    && interp_list.len() <= emc_task_interp_max_len * 2/3) {
                                goto interpret_again;
                            }

			}	// else read was OK, so execute
		    }		// else not emcTaskPlanIsWait
		}		// if interp len is less than max
}

void mdi_execute_abort(void)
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
	log_debug(EMC_DEBUG_TASK_ISSUE, "mdi_execute_hook: MDI command '{}' done\n",
	                               emcStatus->task.command);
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
	    if (interp_error_pending) {
		// Not traj.queue alone: a copy read before the controller
		// ran after the last move was sent still shows an empty
		// queue. And a dwell or an input wait shows in execState.
		if (emcStatus->motion.status != RCS_STATUS::DONE ||
		    emcStatus->task.execState != EMC_TASK_EXEC::DONE) {
		    return;
		}
		// The lines before an interpreter error have run. Stop the
		// program the way an abort does (spindles, IO), so it does not
		// sit at the bad line with the spindle still on.
		emcTaskAbort();
		emcIoAbort(EMC_ABORT::INTERPRETER_ERROR);
		for (int s = 0; s < emcStatus->motion.traj.spindles; s++)
		    emcSpindleAbort(s);
		mdi_execute_abort();
		emcAbortCleanup(EMC_ABORT::INTERPRETER_ERROR,
				"interpreter error");
		return;
	    }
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
	    skip_reset();	// run over: never carry "skipping" into MDI or the next run
	} else {
	    // still executing
        }
}

// Runs. Task is idle (taskRun NONE) until an MDI command or a program
// starts a run, and idle again once the run is over. Nobody sets a task
// mode; the one reported is derived from taskRun (determineMode()).
//
// Motion follows: while idle it is in free or teleop mode, so jogs, wheel
// jogs and homing work; a run puts it in coordinated mode. Motion only
// makes that switch once in position, so a run waits for it before the
// first command leaves interp_list (see coordWaiting in emcTaskExecute()).

// The coolant as it was when a program or MDI paused: resume puts it back,
// as motion does with the spindles (pause_restore_spindles()).
static bool pauseCoolantSaved = false;
static int pauseMist = 0;
static int pauseFlood = 0;

// Set by taskRunStart(), cleared once motion is in coordinated mode.
static bool coordWaiting = false;
static double coordWaitStart = 0.0;
static const double COORD_WAIT_TIMEOUT = 5.0;

// The motion mode and homing at the start of a run, to go back to, and
// the mode the last run went back to.
static EMC_TRAJ_MODE runPriorMode = EMC_TRAJ_MODE::FREE;
static bool runPriorHomed = false;
static EMC_TRAJ_MODE idleMode = EMC_TRAJ_MODE::FREE;
// Set by taskRunEnd() until motion is in idleMode. Task is not DONE while
// a run is on or before that, so a client that waits for DONE and then
// jogs finds motion ready.
static bool idleModePending = false;
static double idleModeSince = 0.0;
static const double IDLE_MODE_TIMEOUT = 1.0;

// Leave idle for a run. Returns -1, with an operator error, if the run may
// not start.
static int taskRunStart(TaskRun run)
{
    const bool mdi = run == TaskRun::MDI;

    if (!all_homed() && !no_force_homing) { //!no_force_homing = force homing before MDI and Auto
        emcOperatorError(mdi ? _("Can't issue MDI command when not homed")
                             : _("Can't run a program when not homed"));
        return -1;
    }
    if (!mdi && emcStatus->task.file[0] == 0) {
        // a step would pause on nothing and never finish
        emcOperatorError(_("Can't run a program: no program is open"));
        return -1;
    }
    if (jogging_is_active()) {
        emcOperatorError(mdi ? _("Can't issue MDI command while jogging")
                             : _("Can't run a program while jogging"));
        return -1;
    }

    // Right after a run the status can still show coordinated mode while
    // motion is on its way back to idleMode, so send the switch anyway.
    runPriorMode = emcStatus->motion.traj.mode;
    if (runPriorMode == EMC_TRAJ_MODE::COORD) {
        runPriorMode = idleMode;
    }
    runPriorHomed = all_homed();
    if (emcTrajSetMode(EMC_TRAJ_MODE::COORD) != 0) {
        emcOperatorError(_("Can't switch motion to coordinated mode"));
        return -1;
    }
    coordWaiting = true;
    coordWaitStart = etime();
    idleModePending = false;

    if (mdi && taskplanopen) {
        // what a switch to MDI mode did: MDI does not run with the
        // program open; PLAN_RUN opens it again
        emcTaskPlanClose();
    }
    // the machine may have moved since the interpreter last looked
    emcTaskPlanSynch();

    taskRun = run;
    return 0;
}

// Back to idle: the motion mode the run started from, or, if homing
// changed in between, world mode when homed and joint mode otherwise.
static void taskRunEnd()
{
    taskRun = TaskRun::NONE;
    coordWaiting = false;
    pauseCoolantSaved = false;

    EMC_TRAJ_MODE mode = all_homed() ? EMC_TRAJ_MODE::TELEOP : EMC_TRAJ_MODE::FREE;
    if (runPriorHomed == (bool)all_homed()) {
        mode = runPriorMode;
    }
    idleMode = mode;
    emcTrajSetMode(mode);
    idleModePending = true;
    idleModeSince = etime();
}

// End the run once the interpreter is idle: a program that ran to its end,
// an MDI command that finished with nothing queued behind it, or anything
// aborted. What an abort leaves on interp_list (the interpreter synch) runs
// while idle.
static void taskRunCheckDone()
{
    if (taskRun == TaskRun::NONE
        || emcStatus->task.interpState != EMC_TASK_INTERP::IDLE) {
        return;
    }
    if (taskRun == TaskRun::MDI
        && (mdi_execute_queue.len() != 0 || mdi_execute_wait || mdi_execute_next)) {
        return;
    }
    taskRunEnd();
}

// The situation the planner decides by: the machine off (or in E-stop), or
// on and idle, running MDI, or running a program, split by what the
// interpreter does. A program whose interpreter is idle was aborted in
// this cycle; taskRunCheckDone() ends the run in the next one. At most one
// of the fields after 'on' is set.
//
// emcTaskPlan() takes it once, before it handles the command, and goes by
// it for the rest of the cycle: handling a command can change task's state
// (a run starts, an abort ends one), and what the planner does after it
// (the readahead) must still go by the situation the command found.
struct Situation {
    bool on;            // the machine is on
    bool idle;          // on, nothing runs
    bool mdi;           // on, running MDI
    bool reading;       // on, running a program, the interpreter reading
    bool waiting;       // on, running a program, the interpreter waiting
    bool paused;        // on, running a program, the interpreter paused
    bool ending;        // on, running a program, the interpreter idle
};

static Situation situation()
{
    const EMC_TASK_STAT &task = emcStatus->task;
    const bool machineOn = task.state == EMC_TASK_STATE::ON;
    const bool program = machineOn && taskRun == TaskRun::PROGRAM;
    return {
        .on = machineOn,
        .idle = machineOn && taskRun == TaskRun::NONE,
        .mdi = machineOn && taskRun == TaskRun::MDI,
        .reading = program && task.interpState == EMC_TASK_INTERP::READING,
        .waiting = program && task.interpState == EMC_TASK_INTERP::WAITING,
        .paused = program && task.interpState == EMC_TASK_INTERP::PAUSED,
        .ending = program && task.interpState == EMC_TASK_INTERP::IDLE,
    };
}

/*
  isImmediate()

  The commands emcTaskPlan() passes straight to emcTaskIssueCommand(), by
  what task is doing. Everything else is handled, or refused, by the table
  for the state task is in.
  */
static bool isImmediate(NMLTYPE type, const Situation &s)
{
    const bool program = s.on && taskRun == TaskRun::PROGRAM;

    switch (type) {
        // in any state
    case EMC_JOINT_SET_BACKLASH_TYPE:
    case EMC_JOINT_UNHOME_TYPE:
    case EMC_TRAJ_SET_SCALE_TYPE:
    case EMC_TRAJ_SET_RAPID_SCALE_TYPE:
    case EMC_TRAJ_SET_MAX_VELOCITY_TYPE:
    case EMC_TRAJ_SET_SPINDLE_SCALE_TYPE:
    case EMC_TRAJ_SET_FO_ENABLE_TYPE:
    case EMC_TRAJ_SET_FH_ENABLE_TYPE:
    case EMC_TRAJ_SET_SO_ENABLE_TYPE:
    case EMC_TASK_SET_STATE_TYPE:
    case EMC_TASK_ABORT_TYPE:
    case EMC_TASK_PLAN_SET_OPTIONAL_STOP_TYPE:
    case EMC_TASK_PLAN_SET_BLOCK_DELETE_TYPE:
    case EMC_TRAJ_CLEAR_PROBE_TRIPPED_FLAG_TYPE:
    case EMC_TRAJ_PROBE_TYPE:
    case EMC_AUX_INPUT_WAIT_TYPE:
    case EMC_TRAJ_RIGID_TAP_TYPE:
    case EMC_SET_DEBUG_TYPE:
        return true;

        // only while the machine is off or in E-stop
    case EMC_JOINT_LOAD_COMP_TYPE:
        return !s.on;

        // once the machine is on, whatever runs
    case EMC_COOLANT_MIST_ON_TYPE:
    case EMC_COOLANT_MIST_OFF_TYPE:
    case EMC_COOLANT_FLOOD_ON_TYPE:
    case EMC_COOLANT_FLOOD_OFF_TYPE:
    case EMC_SPINDLE_INCREASE_TYPE:
    case EMC_SPINDLE_DECREASE_TYPE:
    case EMC_SPINDLE_CONSTANT_TYPE:
    case EMC_TASK_PLAN_PAUSE_TYPE:
    case EMC_TASK_PLAN_REVERSE_TYPE:
    case EMC_TASK_PLAN_FORWARD_TYPE:
    case EMC_TASK_PLAN_RESUME_TYPE:
    case EMC_TASK_PLAN_OPTIONAL_STOP_TYPE:
        return s.on;

        // once the machine is on, unless a program runs and is not paused
    case EMC_SPINDLE_SPEED_TYPE:
    case EMC_SPINDLE_ORIENT_TYPE:
    case EMC_SPINDLE_WAIT_ORIENT_COMPLETE_TYPE:
    case EMC_SPINDLE_ON_TYPE:
    case EMC_SPINDLE_OFF_TYPE:
    case EMC_SPINDLE_BRAKE_RELEASE_TYPE:
    case EMC_SPINDLE_BRAKE_ENGAGE_TYPE:
        return s.on && (!program || emcStatus->task.interpState == EMC_TASK_INTERP::PAUSED);

        // unless a program runs
    case EMC_TASK_PLAN_INIT_TYPE:
    case EMC_TASK_PLAN_OPEN_TYPE:
    case EMC_TASK_PLAN_CLOSE_TYPE:
    case EMC_TASK_PLAN_SYNCH_TYPE:
    case EMC_MOTION_SET_DOUT_TYPE:
    case EMC_MOTION_SET_AOUT_TYPE:
    case EMC_MOTION_ADAPTIVE_TYPE:
        return !program;

        // unless a program or MDI runs
    case EMC_TRAJ_SET_TELEOP_ENABLE_TYPE:
        return !s.on || taskRun == TaskRun::NONE;
    }
    return false;
}

// The tool commands go through interp_list: no more reading until they
// are done, then the interpreter synchs.
static void queueToolCommand(NMLmsg *cmd)
{
    switch (cmd->_type) {
    case EMC_TOOL_LOAD_TOOL_TABLE_TYPE:
        emcTaskQueueCommand(std::make_unique<EMC_TOOL_LOAD_TOOL_TABLE>(*static_cast<EMC_TOOL_LOAD_TOOL_TABLE*>(cmd)));
        break;
    case EMC_TOOL_SET_OFFSET_TYPE:
        emcTaskQueueCommand(std::make_unique<EMC_TOOL_SET_OFFSET>(*static_cast<EMC_TOOL_SET_OFFSET*>(cmd)));
        break;
    case EMC_TOOL_SET_NUMBER_TYPE:
        emcTaskQueueCommand(std::make_unique<EMC_TOOL_SET_NUMBER>(*static_cast<EMC_TOOL_SET_NUMBER*>(cmd)));
        break;
    }
    // signify no more reading
    emcTaskPlanSetWait();
    // then resynch interpreter
    emcTaskQueueTaskPlanSynchCmd();
}

// Start a run from idle with cmd, see taskRunStart().
static int taskRunIssue(TaskRun run, NMLmsg *cmd)
{
    int retval = taskRunStart(run);
    if (retval == 0) {
        retval = emcTaskIssueCommand(cmd);
        if (retval != 0) {
            taskRunEnd();
        }
    }
    return retval;
}

// Coolant across a pause, see pauseCoolantSaved.
static void pauseSaveCoolant()
{
    if (pauseCoolantSaved) {
        return;
    }
    pauseMist = emcStatus->io.coolant.mist;
    pauseFlood = emcStatus->io.coolant.flood;
    pauseCoolantSaved = true;
}

static void pauseRestoreCoolant(bool resuming)
{
    if (!pauseCoolantSaved) {
        return;
    }
    if (emcStatus->io.coolant.mist != pauseMist) {
        pauseMist ? emcCoolantMistOn() : emcCoolantMistOff();
    }
    if (emcStatus->io.coolant.flood != pauseFlood) {
        pauseFlood ? emcCoolantFloodOn() : emcCoolantFloodOff();
    }
    // a step pauses again, with the same coolant to come back to
    pauseCoolantSaved = !resuming;
}

// A jog while a program or MDI is paused moves the axes off the paused
// position, and resuming brings them back first (motion, axis_pause_*()).
// Only axes jog, and only once the pause has stopped the motion.
static int pausedJog(NMLmsg *cmd)
{
    int jjogmode = 0;

    switch (cmd->_type) {
    case EMC_JOG_STOP_TYPE:
        return emcTaskIssueCommand(cmd);
    case EMC_JOG_CONT_TYPE:
        jjogmode = static_cast<EMC_JOG_CONT *>(cmd)->jjogmode;
        break;
    case EMC_JOG_INCR_TYPE:
        jjogmode = static_cast<EMC_JOG_INCR *>(cmd)->jjogmode;
        break;
    }
    if (jjogmode) {
        emcOperatorError(_("Can't jog a joint while paused, jog an axis"));
        return -1;
    }
    if (!emcStatus->motion.pause_jog_ok) {
        emcOperatorError(_("Can't jog until the paused motion has stopped"));
        return -1;
    }
    return emcTaskIssueCommand(cmd);
}

// What the planner does itself with a command in this situation, instead
// of passing it through or refusing it. False if there is nothing special.
static bool planSpecial(NMLmsg *cmd, const Situation &s, int &retval)
{
    switch (cmd->_type) {
    case EMC_JOINT_OVERRIDE_LIMITS_TYPE:
        // with the machine off: only while nothing runs, ignored otherwise
        if (s.idle || (!s.on && taskRun == TaskRun::NONE)) {
            retval = emcTaskIssueCommand(cmd);
        }
        return s.idle || !s.on;

        // homing and the soft limits, while nothing runs
    case EMC_JOINT_SET_MAX_POSITION_LIMIT_TYPE:
    case EMC_JOINT_SET_MIN_POSITION_LIMIT_TYPE:
    case EMC_JOINT_HOME_TYPE:
        if (!s.idle) {
            return false;
        }
        retval = emcTaskIssueCommand(cmd);
        return true;

        // jogs, while nothing runs or what runs is paused
    case EMC_JOG_CONT_TYPE:
    case EMC_JOG_INCR_TYPE:
    case EMC_JOG_STOP_TYPE:
        if (s.idle) {
            retval = emcTaskIssueCommand(cmd);
            return true;
        }
        if (s.paused
            || (s.mdi && (emcStatus->task.interpState == EMC_TASK_INTERP::PAUSED
                          || cmd->_type == EMC_JOG_STOP_TYPE))) {
            retval = pausedJog(cmd);
            return true;
        }
        return false;

    case EMC_TOOL_LOAD_TOOL_TABLE_TYPE:
    case EMC_TOOL_SET_OFFSET_TYPE:
    case EMC_TOOL_SET_NUMBER_TYPE:
        if (!s.on || s.idle
            || (s.mdi && cmd->_type != EMC_TOOL_SET_NUMBER_TYPE)) {
            queueToolCommand(cmd);
            return true;
        }
        return false;

        // the commands that start a run
    case EMC_TASK_PLAN_EXECUTE_TYPE:
        if (!s.idle && !s.mdi) {
            return false;
        }
        if (s.idle) {
            // an MDI command from idle starts an MDI run
            retval = taskRunStart(TaskRun::MDI);
            if (retval != 0) {
                return true;
            }
        }
        // If there are no queued MDI commands, no commands in
        // interp_list, and waitFlag isn't set, then this new
        // incoming MDI command can just be issued directly.
        // Otherwise we need to queue it and deal with it
        // later.  A kinematics switch task still waits on ends
        // in a resynch: a line read before it is read under the
        // old kinematics.  The switch of an abort routine sets
        // no waitFlag, so ask for it here; that routine's commands
        // are still in interp_list when the MDI starts from idle.
        if ((mdi_execute_queue.len() == 0)
            && (interp_list.len() == 0)
            && (emcTaskCommand == NULL)
            && (emcTaskPlanIsWait() == 0)
            && (emcStatus->task.execState != EMC_TASK_EXEC::WAITING_FOR_KINS_SWITCH)) {
            retval = emcTaskIssueCommand(cmd);
            if (retval != 0 && s.idle) {
                taskRunEnd();
            }
        } else {
            auto queued = std::make_unique<EMC_TASK_PLAN_EXECUTE>();
            rtapi_strlcpy(queued->command, static_cast<EMC_TASK_PLAN_EXECUTE*>(cmd)->command, sizeof(queued->command));
            mdi_execute_queue.append(std::move(queued));
            emcStatus->task.queuedMDIcommands = mdi_execute_queue.len();
            // not idle while an MDI waits its turn: the status
            // that echoes it must not read as done
            emcStatus->task.interpState = EMC_TASK_INTERP::READING;
        }
        return true;

    case EMC_TASK_PLAN_RUN_TYPE:
        if (!s.idle) {
            return false;
        }
        retval = taskRunIssue(TaskRun::PROGRAM, cmd);
        return true;

    case EMC_TASK_PLAN_STEP_TYPE:
        if (s.idle) {
            // handles case where first action is to step the program
            taskPlanRunCmd.line = 0;	// run from start
            /*! \todo FIXME-- can have GUI set this; send a run instead of a
               step */
            retval = taskRunIssue(TaskRun::PROGRAM, &taskPlanRunCmd);
            if (retval != 0) {
                return true;
            }
            emcTrajPause();
            if (emcStatus->task.interpState != EMC_TASK_INTERP::PAUSED) {
                interpResumeState = emcStatus->task.interpState;
            }
            emcStatus->task.interpState = EMC_TASK_INTERP::PAUSED;
            emcStatus->task.task_paused = 1;
            return true;
        }
        if (s.reading || s.waiting) {
            emcStatus->motion.traj.single_stepping = 1;
            stepping = 1;	// set stepping mode in case it's not
            steppingWait = 0;	// clear the wait
            return true;
        }
        if (s.paused) {
            emcStatus->motion.traj.single_stepping = 1;
            stepping = 1;
            steppingWait = 0;
            pauseRestoreCoolant(false);
            if (emcStatus->motion.traj.paused &&
                emcStatus->motion.traj.queue > 0) {
                // there are pending motions paused; step them
                emcTrajStep();
            } else {
                emcStatus->task.interpState = interpResumeState;
            }
            emcStatus->task.task_paused = 1;
            return true;
        }
        return false;
    }
    return false;
}

static void refuse(NMLTYPE type, const Situation &s)
{
    const char *name = emc_symbol_lookup(type);
    if (!s.on) {
        emcOperatorError(_("command (%s) cannot be executed until the machine is out of E-stop and turned on"), name);
    } else if (s.idle) {
        emcOperatorError(_("can't do that (%s:%d) while idle"), name, (int) type);
    } else if (s.mdi) {
        emcOperatorError(_("can't do that (%s) while MDI is running"), name);
    } else if (s.reading || s.waiting) {
        emcOperatorError(_("can't do that (%s) while a program runs, with the interpreter %s"), name,
            s.reading ? "reading" : "waiting");
    } else if (s.paused) {
        emcOperatorError(_("can't do that (%s) while a program runs, with the interpreter paused"), name);
    }
}

/*
  emcTaskPlan()

  Planner for NC code or manual operations

  cmd is the new command to handle this cycle, or NULL if there is none.
  It is only used for the duration of the call.

  A command is handled by the planner itself (planSpecial()), passed
  straight through (isImmediate()), or refused.
  */
static int emcTaskPlan(NMLmsg *cmd)
{
    const NMLTYPE type = cmd ? cmd->_type : 0;
    int retval = 0;

    // Always display messages. A mode change is accepted in any state and
    // does nothing, see EMC_TASK_SET_MODE_TYPE in emcTaskIssueCommand().
    switch (type) {
    case EMC_OPERATOR_ERROR_TYPE:
    case EMC_OPERATOR_TEXT_TYPE:
    case EMC_OPERATOR_DISPLAY_TYPE:
    case EMC_TASK_SET_MODE_TYPE:
        return emcTaskIssueCommand(cmd);
    }

    taskRunCheckDone();
    const Situation s = situation();
    if (s.ending) {
        return 0;
    }

    switch (type) {
    case 0:
    case EMC_NULL_TYPE:
        // no command
        break;

    default:
        if (planSpecial(cmd, s, retval)) {
            break;
        }
        if (isImmediate(type, s)) {
            retval = emcTaskIssueCommand(cmd);
            if (s.reading) {
                // no readahead this cycle
                return retval;
            }
            break;
        }
        refuse(type, s);
        retval = -1;
        break;
    }

    if (s.reading) {
        readahead_reading();
    } else if (s.waiting) {
        readahead_waiting();
    } else if (s.mdi) {
        mdi_execute_hook();
    }

    return retval;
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
	homingWaiting = false; // default; set true below only if we actually issue a home
	{
	    const int target_joint = reinterpret_cast<EMC_JOINT_HOME *>(cmd)->joint;
	    if (!issuingQueuedCommand) {
		// Immediate command (the GUI Home button, halui, linuxcncrsh):
		// pass it straight through, exactly as before this sequencing
		// existed. Nothing waits as commandWaits() says for an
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
		// stays stuck at FREE and the rest of the program or MDI
		// command cannot move.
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
	retval = emcJointUnhome(reinterpret_cast<EMC_JOINT_UNHOME *>(cmd)->joint);
	break;

    case EMC_JOG_CONT_TYPE: {
	auto jog_cont_msg = reinterpret_cast<EMC_JOG_CONT *>(cmd);
	retval = emcJogCont(jog_cont_msg->joint_or_axis,
                            jog_cont_msg->vel,
                            jog_cont_msg->jjogmode);
	break;
    }

    case EMC_JOG_STOP_TYPE: {
	auto jog_stop_msg = reinterpret_cast<EMC_JOG_STOP *>(cmd);
	retval = emcJogStop(jog_stop_msg->joint_or_axis,
                            jog_stop_msg->jjogmode);
	break;
    }

    case EMC_JOG_INCR_TYPE: {
	auto jog_incr_msg = reinterpret_cast<EMC_JOG_INCR *>(cmd);
	retval = emcJogIncr(jog_incr_msg->joint_or_axis,
			    jog_incr_msg->incr,
                            jog_incr_msg->vel,
                            jog_incr_msg->jjogmode);
	break;
    }

    case EMC_JOINT_SET_BACKLASH_TYPE: {
	auto set_backlash_msg = reinterpret_cast<EMC_JOINT_SET_BACKLASH *>(cmd);
	retval =
	    emcJointSetBacklash(set_backlash_msg->joint,
			       set_backlash_msg->backlash);
	break;
    }

    case EMC_JOINT_SET_MAX_POSITION_LIMIT_TYPE: {
	auto set_max_limit_msg = reinterpret_cast<EMC_JOINT_SET_MAX_POSITION_LIMIT *>(cmd);
	retval = emcJointSetMaxPositionLimit(set_max_limit_msg->joint,
					    set_max_limit_msg->limit);
	break;
    }

    case EMC_JOINT_SET_MIN_POSITION_LIMIT_TYPE: {
	auto set_min_limit_msg = reinterpret_cast<EMC_JOINT_SET_MIN_POSITION_LIMIT *>(cmd);
	retval = emcJointSetMinPositionLimit(set_min_limit_msg->joint,
					    set_min_limit_msg->limit);
	break;
    }

    case EMC_JOINT_OVERRIDE_LIMITS_TYPE:
	retval = emcJointOverrideLimits(reinterpret_cast<EMC_JOINT_OVERRIDE_LIMITS *>(cmd)->joint);
	break;

    case EMC_JOINT_LOAD_COMP_TYPE: {
	auto joint_load_comp_msg = reinterpret_cast<EMC_JOINT_LOAD_COMP *>(cmd);
	retval = emcJointLoadComp(joint_load_comp_msg->joint,
				 joint_load_comp_msg->file,
				 joint_load_comp_msg->type);
	break;
    }

	// traj commands

    case EMC_TRAJ_SET_SCALE_TYPE:
	retval = emcTrajSetScale(reinterpret_cast<EMC_TRAJ_SET_SCALE *>(cmd)->scale);
	break;

    case EMC_TRAJ_SET_RAPID_SCALE_TYPE:
	retval = emcTrajSetRapidScale(reinterpret_cast<EMC_TRAJ_SET_RAPID_SCALE *>(cmd)->scale);
	break;

    case EMC_TRAJ_SET_MAX_VELOCITY_TYPE:
	retval = emcTrajSetMaxVelocity(reinterpret_cast<EMC_TRAJ_SET_MAX_VELOCITY *>(cmd)->velocity);
	break;

    case EMC_TRAJ_SET_SPINDLE_SCALE_TYPE: {
	auto emcTrajSetSpindleScaleMsg = reinterpret_cast<EMC_TRAJ_SET_SPINDLE_SCALE *>(cmd);
	retval = emcTrajSetSpindleScale(emcTrajSetSpindleScaleMsg->spindle,
                                    emcTrajSetSpindleScaleMsg->scale);
	break;
    }

    case EMC_TRAJ_SET_FO_ENABLE_TYPE:
	retval = emcTrajSetFOEnable((reinterpret_cast<EMC_TRAJ_SET_FO_ENABLE *>(cmd))->mode);  // feed override enable/disable
	break;

    case EMC_TRAJ_SET_FH_ENABLE_TYPE:
	retval = emcTrajSetFHEnable((reinterpret_cast<EMC_TRAJ_SET_FH_ENABLE *>(cmd))->mode); //feed hold enable/disable
	break;

    case EMC_TRAJ_SET_SO_ENABLE_TYPE:
	retval = emcTrajSetSOEnable((reinterpret_cast<EMC_TRAJ_SET_SO_ENABLE *>(cmd))->mode); //spindle speed override enable/disable
	break;

    case EMC_TRAJ_LINEAR_MOVE_TYPE: {
	emcTrajUpdateTag((reinterpret_cast<EMC_TRAJ_LINEAR_MOVE *>(cmd))->tag);
	auto emcTrajLinearMoveMsg = reinterpret_cast<EMC_TRAJ_LINEAR_MOVE *>(cmd);
        retval = emcTrajLinearMove(emcTrajLinearMoveMsg->end,
                                   emcTrajLinearMoveMsg->type, emcTrajLinearMoveMsg->vel,
                                   emcTrajLinearMoveMsg->ini_maxvel, emcTrajLinearMoveMsg->acc, emcTrajLinearMoveMsg->ini_maxjerk,
                                   emcTrajLinearMoveMsg->vlimit_scale,
                                   emcTrajLinearMoveMsg->indexer_jnum);
	break;
    }

    case EMC_TRAJ_JOINT_MOVE_TYPE: {
	EMC_TRAJ_JOINT_MOVE *jm = reinterpret_cast<EMC_TRAJ_JOINT_MOVE *>(cmd);
	emcTrajUpdateTag(jm->tag);
	retval = emcTrajJointMove(jm->end, jm->joints, jm->have_joints, jm->seconds);
	break;
    }

    case EMC_TRAJ_CIRCULAR_MOVE_TYPE: {
	emcTrajUpdateTag((reinterpret_cast<EMC_TRAJ_LINEAR_MOVE *>(cmd))->tag);
	auto emcTrajCircularMoveMsg = reinterpret_cast<EMC_TRAJ_CIRCULAR_MOVE *>(cmd);
        retval = emcTrajCircularMove(emcTrajCircularMoveMsg->end,
                emcTrajCircularMoveMsg->center, emcTrajCircularMoveMsg->normal,
                emcTrajCircularMoveMsg->turn, emcTrajCircularMoveMsg->type,
                emcTrajCircularMoveMsg->vel,
                emcTrajCircularMoveMsg->ini_maxvel,
                emcTrajCircularMoveMsg->acc, emcTrajCircularMoveMsg->ini_maxjerk,
                emcTrajCircularMoveMsg->vlimit_scale);
	break;
    }

    case EMC_TRAJ_DELAY_TYPE:
	// set the timeout clock to expire at 'now' + delay time
	taskExecDelayTimeout = etime() + reinterpret_cast<EMC_TRAJ_DELAY *>(cmd)->delay;
	retval = 0;
	break;

    case EMC_TRAJ_SET_TERM_COND_TYPE: {
	auto emcTrajSetTermCondMsg = reinterpret_cast<EMC_TRAJ_SET_TERM_COND *>(cmd);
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
    }

    case EMC_TRAJ_SET_SPINDLESYNC_TYPE: {
        auto emcTrajSetSpindlesyncMsg = reinterpret_cast<EMC_TRAJ_SET_SPINDLESYNC *>(cmd);
        retval = emcTrajSetSpindleSync(emcTrajSetSpindlesyncMsg->spindle, emcTrajSetSpindlesyncMsg->feed_per_revolution, emcTrajSetSpindlesyncMsg->velocity_mode, emcTrajSetSpindlesyncMsg->angular_offset_degrees);
        break;
    }

    case EMC_TRAJ_SET_OFFSET_TYPE: {
	// update tool offset
	EMC_TRAJ_SET_OFFSET *msg = reinterpret_cast<EMC_TRAJ_SET_OFFSET *>(cmd);
	emcStatus->task.toolOffset = msg->offset;
        retval = emcTrajSetOffset(emcStatus->task.toolOffset,
                                  msg->have_point ? &msg->point : nullptr);
	break;
    }

    case EMC_TRAJ_SET_ROTATION_TYPE:
        emcStatus->task.rotation_xy = (reinterpret_cast<EMC_TRAJ_SET_ROTATION *>(cmd))->rotation;
        retval = 0;
        break;

    case EMC_TRAJ_SET_G68_TYPE: {
        EMC_TRAJ_SET_G68 *g68 = reinterpret_cast<EMC_TRAJ_SET_G68 *>(cmd);
        emcStatus->task.g68_offset = g68->origin;
        for (int i = 0; i < 9; i++) { emcStatus->task.g68_rotation[i] = g68->rotation[i]; }
        emcStatus->task.g68_active = g68->active;
        retval = 0;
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

    case EMC_AUX_INPUT_WAIT_TYPE: {
	auto emcAuxInputWaitMsg = reinterpret_cast<EMC_AUX_INPUT_WAIT *>(cmd);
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
    }

    case EMC_SPINDLE_WAIT_ORIENT_COMPLETE_TYPE:
	taskExecDelayTimeout = etime() + reinterpret_cast<EMC_SPINDLE_WAIT_ORIENT_COMPLETE *>(cmd)->timeout;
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

    case EMC_SPINDLE_SPEED_TYPE: {
	auto spindle_speed_msg = reinterpret_cast<EMC_SPINDLE_SPEED *>(cmd);
	retval = emcSpindleSpeed(spindle_speed_msg->spindle, spindle_speed_msg->speed,
			spindle_speed_msg->factor, spindle_speed_msg->xoffset);
	break;
    }

    case EMC_SPINDLE_ORIENT_TYPE: {
	auto spindle_orient_msg = reinterpret_cast<EMC_SPINDLE_ORIENT *>(cmd);
	retval = emcSpindleOrient(spindle_orient_msg->spindle, spindle_orient_msg->orientation,
			spindle_orient_msg->mode);
	break;
    }

    case EMC_SPINDLE_ON_TYPE: {
	auto spindle_on_msg = reinterpret_cast<EMC_SPINDLE_ON *>(cmd);
	retval = emcSpindleOn(spindle_on_msg->spindle, spindle_on_msg->speed,
			spindle_on_msg->factor, spindle_on_msg->xoffset, spindle_on_msg->wait_for_spindle_at_speed);
	break;
    }

    case EMC_SPINDLE_OFF_TYPE: {
	auto spindle_off_msg = reinterpret_cast<EMC_SPINDLE_OFF *>(cmd);
	retval = emcSpindleOff(spindle_off_msg->spindle, spindle_off_msg->wait_for_spindle_at_speed);
	break;
    }

    case EMC_SPINDLE_BRAKE_RELEASE_TYPE:
	retval = emcSpindleBrakeRelease(reinterpret_cast<EMC_SPINDLE_BRAKE_RELEASE *>(cmd)->spindle);
	break;

    case EMC_SPINDLE_INCREASE_TYPE:
	retval = emcSpindleIncrease(reinterpret_cast<EMC_SPINDLE_INCREASE *>(cmd)->spindle);
	break;

    case EMC_SPINDLE_DECREASE_TYPE:
    retval = emcSpindleDecrease(reinterpret_cast<EMC_SPINDLE_DECREASE *>(cmd)->spindle);
	break;

    case EMC_SPINDLE_CONSTANT_TYPE:
    retval = emcSpindleConstant(reinterpret_cast<EMC_SPINDLE_CONSTANT *>(cmd)->spindle);
	break;

    case EMC_SPINDLE_BRAKE_ENGAGE_TYPE:
    retval = emcSpindleBrakeEngage(reinterpret_cast<EMC_SPINDLE_BRAKE_ENGAGE *>(cmd)->spindle);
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
	retval = emcToolPrepare(reinterpret_cast<EMC_TOOL_PREPARE *>(cmd)->tool);
	break;

    case EMC_TOOL_LOAD_TYPE:
	retval = emcToolLoad();
	break;

    case EMC_TOOL_LOAD_TOOL_TABLE_TYPE:
	retval = emcToolLoadToolTable(reinterpret_cast<EMC_TOOL_LOAD_TOOL_TABLE *>(cmd)->file);
	break;

    case EMC_TOOL_SET_OFFSET_TYPE: {
	auto emc_tool_set_offset_msg = reinterpret_cast<EMC_TOOL_SET_OFFSET *>(cmd);
	retval = emcToolSetOffset(emc_tool_set_offset_msg->toolno,
                                  emc_tool_set_offset_msg->offset,
                                  emc_tool_set_offset_msg->diameter,
                                  emc_tool_set_offset_msg->frontangle,
                                  emc_tool_set_offset_msg->backangle,
                                  emc_tool_set_offset_msg->orientation);
	break;
    }

    case EMC_TOOL_SET_NUMBER_TYPE:
	retval = emcToolSetNumber(reinterpret_cast<EMC_TOOL_SET_NUMBER *>(cmd)->tool);
	break;

	// task commands

    case EMC_TASK_ABORT_TYPE:
	// abort everything
	skip_reset();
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
	// The task mode reports what task is running (determineMode()) and
	// cannot be set. Accept the request so existing clients keep working.
	retval = 0;
	break;

    case EMC_TASK_SET_STATE_TYPE:
	retval = emcTaskSetState(reinterpret_cast<EMC_TASK_SET_STATE *>(cmd)->state);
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

    case EMC_TASK_PLAN_OPEN_TYPE: {
        auto open_msg = reinterpret_cast<EMC_TASK_PLAN_OPEN *>(cmd);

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
    }

    case EMC_TASK_PLAN_EXECUTE_TYPE: {
	emcStatus->motion.traj.single_stepping = 0;
	stepping = 0;
	steppingWait = 0;
	auto execute_msg = reinterpret_cast<EMC_TASK_PLAN_EXECUTE *>(cmd);
	// taskRunStart() has checked homing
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
	    if (mdi_execute_level < 0)
		mdi_execute_level = level;

	    execRetval = emcTaskPlanExecute(command, 0);
            execRetval = canon_refusal(execRetval, false);

	    level = emcTaskPlanLevel();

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
    }

    case EMC_TASK_PLAN_RUN_TYPE:
	// taskRunStart() has checked homing
	emcStatus->motion.traj.single_stepping = 0;
	stepping = 0;
	steppingWait = 0;
	if (!taskplanopen && emcStatus->task.file[0] != 0) {
	    emcTaskPlanOpen(emcStatus->task.file);
	}
	programStartLine = reinterpret_cast<EMC_TASK_PLAN_RUN *>(cmd)->line;
	skip_reset();
	_task_skipping = (programStartLine != 0);
	emcStatus->task.interpState = EMC_TASK_INTERP::READING;
	emcStatus->task.task_paused = 0;
	retval = 0;
	break;

    case EMC_TASK_PLAN_PAUSE_TYPE:
	pauseSaveCoolant();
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
	    pauseSaveCoolant();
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
	// motion puts the spindles back and returns from jogs while paused
	// before it goes on
	pauseRestoreCoolant(true);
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
	emcTaskPlanSetOptionalStop(reinterpret_cast<EMC_TASK_PLAN_SET_OPTIONAL_STOP *>(cmd)->state);
	retval = 0;
	break;

    case EMC_TASK_PLAN_SET_BLOCK_DELETE_TYPE:
	emcTaskPlanSetBlockDelete(reinterpret_cast<EMC_TASK_PLAN_SET_BLOCK_DELETE *>(cmd)->state);
	retval = 0;
	break;

    case EMC_TRAJ_SELECT_KINS_TYPE:
	retval =  emcSelectKinsType(reinterpret_cast<EMC_TRAJ_SELECT_KINS *>(cmd)->switchkins_type);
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

// What a command from interp_list waits for before it is issued, and what
// task waits for after it, before the next command goes out. Commands that
// emcTaskPlan() issues directly do not come through here.
struct Waits {
    EMC_TASK_EXEC before;
    EMC_TASK_EXEC after;
};

static Waits commandWaits(NMLmsg *cmd)
{
    const EMC_TASK_EXEC DONE = EMC_TASK_EXEC::DONE;
    const EMC_TASK_EXEC MOTION = EMC_TASK_EXEC::WAITING_FOR_MOTION;
    const EMC_TASK_EXEC IO = EMC_TASK_EXEC::WAITING_FOR_IO;
    const EMC_TASK_EXEC ALL = EMC_TASK_EXEC::WAITING_FOR_MOTION_AND_IO;

    switch (cmd->_type) {
    // these go out when everything before them is done; nothing blends
    // into a probe or a rigid tap
    case EMC_OPERATOR_ERROR_TYPE:
    case EMC_OPERATOR_TEXT_TYPE:
    case EMC_OPERATOR_DISPLAY_TYPE:
    case EMC_TRAJ_PROBE_TYPE:
    case EMC_TRAJ_RIGID_TAP_TYPE:
    case EMC_TRAJ_CLEAR_PROBE_TRIPPED_FLAG_TYPE:
    case EMC_TOOL_LOAD_TYPE:
    case EMC_TOOL_LOAD_TOOL_TABLE_TYPE:
    case EMC_TOOL_SET_OFFSET_TYPE:
    case EMC_COOLANT_MIST_ON_TYPE:
    case EMC_COOLANT_MIST_OFF_TYPE:
    case EMC_COOLANT_FLOOD_ON_TYPE:
    case EMC_COOLANT_FLOOD_OFF_TYPE:
    case EMC_SPINDLE_SPEED_TYPE:
    case EMC_SPINDLE_ON_TYPE:
    case EMC_SPINDLE_OFF_TYPE:
    case EMC_SPINDLE_ORIENT_TYPE:
    case EMC_TASK_PLAN_PAUSE_TYPE:
    case EMC_TASK_PLAN_OPTIONAL_STOP_TYPE:
    case EMC_TASK_PLAN_END_TYPE:
    case EMC_TASK_PLAN_INIT_TYPE:
    case EMC_TASK_PLAN_RUN_TYPE:
    case EMC_TASK_PLAN_SYNCH_TYPE:
    case EMC_TASK_PLAN_EXECUTE_TYPE:
        return {ALL, DONE};

    case EMC_SYSTEM_CMD_TYPE:
        return {ALL, EMC_TASK_EXEC::WAITING_FOR_SYSTEM_CMD};

    case EMC_TRAJ_DELAY_TYPE:
    case EMC_AUX_INPUT_WAIT_TYPE:
        return {ALL, EMC_TASK_EXEC::WAITING_FOR_DELAY};

    case EMC_SPINDLE_WAIT_ORIENT_COMPLETE_TYPE:
        return {ALL, EMC_TASK_EXEC::WAITING_FOR_SPINDLE_ORIENTED};

    case EMC_TRAJ_SELECT_KINS_TYPE:
        return {ALL, EMC_TASK_EXEC::WAITING_FOR_KINS_SWITCH};

    // moves, and what travels with them, queue up in motion
    case EMC_TRAJ_LINEAR_MOVE_TYPE:
    case EMC_TRAJ_JOINT_MOVE_TYPE:
    case EMC_TRAJ_CIRCULAR_MOVE_TYPE:
    case EMC_TRAJ_SET_TERM_COND_TYPE:
    case EMC_TRAJ_SET_SPINDLESYNC_TYPE:
    case EMC_TRAJ_SET_FO_ENABLE_TYPE:
    case EMC_TRAJ_SET_FH_ENABLE_TYPE:
    case EMC_TRAJ_SET_SO_ENABLE_TYPE:
    case EMC_TOOL_PREPARE_TYPE:
    case EMC_TOOL_SET_NUMBER_TYPE:
        return {IO, DONE};

    // offsets apply after the motions before them
    case EMC_TRAJ_SET_OFFSET_TYPE:
    case EMC_TRAJ_SET_G5X_TYPE:
    case EMC_TRAJ_SET_G92_TYPE:
    case EMC_TRAJ_SET_ROTATION_TYPE:
    case EMC_TRAJ_SET_G68_TYPE:
    case EMC_MOTION_ADAPTIVE_TYPE:
        return {MOTION, DONE};

    // an output that is not set "now" is queued in motion with the moves
    case EMC_MOTION_SET_AOUT_TYPE:
        return {static_cast<EMC_MOTION_SET_AOUT *>(cmd)->now ? MOTION : DONE, DONE};
    case EMC_MOTION_SET_DOUT_TYPE:
        return {static_cast<EMC_MOTION_SET_DOUT *>(cmd)->now ? MOTION : DONE, DONE};

    // G28.2: drain the motion before it, then wait for the homing.
    // homingWaiting is set when it is issued, see issuingQueuedCommand.
    case EMC_JOINT_HOME_TYPE:
        return {MOTION, homingWaiting ? EMC_TASK_EXEC::WAITING_FOR_HOMING : DONE};
    }

    if (emc_debug & EMC_DEBUG_TASK_ISSUE) {
        log_error("execute: unrecognized command {}:{}\n",
                (int)cmd->_type, emc_symbol_lookup(cmd->_type));
    }
    return {EMC_TASK_EXEC::ERROR, DONE};
}

// While stepping, everything holds once the step has moved on to another
// line, until the next step is given.
static bool steppingHolds()
{
    if (!stepping) {
        return false;
    }
    if (!steppingWait) {
        steppingWait = 1;
        steppedLine = emcStatus->task.currentLine;
        return false;
    }
    return emcStatus->task.currentLine != steppedLine;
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
        if (steppingHolds()) {
            break;
        }
        if (coordWaiting) {
            // a run has just started; see taskRunStart()
            if (emcStatus->motion.traj.mode == EMC_TRAJ_MODE::COORD) {
                coordWaiting = false;
            } else {
                if (etime() - coordWaitStart > COORD_WAIT_TIMEOUT) {
                    coordWaiting = false;
                    emcOperatorError(_("Motion did not switch to coordinated mode"));
                    emcStatus->task.execState = EMC_TASK_EXEC::ERROR;
                    retval = -1;
                }
                break;
            }
        }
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
                        emcStatus->task.execState = commandWaits(emcTaskCommand.get()).before;
                    }
                }
            } else {
                // have an outstanding command
                // This is the one emcTaskIssueCommand() call site followed by
                // the wait commandWaits() names, i.e. the only one whose commands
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
                    emcStatus->task.execState = commandWaits(emcTaskCommand.get()).after;
                    emcTaskEager = 1;
                }
                emcTaskCommand = NULL;	// reset it
            }
        }
        break;

    case EMC_TASK_EXEC::WAITING_FOR_MOTION_QUEUE:
        if (steppingHolds()) {
            break;
        }
        if (!emcStatus->motion.traj.queueFull) {
            if (NULL != emcTaskCommand) {
                emcStatus->task.execState = commandWaits(emcTaskCommand.get()).before;
                emcTaskEager = 1;
            } else {
                emcStatus->task.execState = EMC_TASK_EXEC::DONE;
                emcTaskEager = 1;
            }
        }
        break;

    case EMC_TASK_EXEC::WAITING_FOR_MOTION:
        if (steppingHolds()) {
            break;
        }
        if (emcStatus->motion.status == RCS_STATUS::ERROR) {
            // emcOperatorError(0, "error in motion controller");
            emcStatus->task.execState = EMC_TASK_EXEC::ERROR;
        } else if (emcStatus->motion.status == RCS_STATUS::DONE) {
            emcStatus->task.execState = EMC_TASK_EXEC::DONE;
            emcTaskEager = 1;
        }
        break;

    case EMC_TASK_EXEC::WAITING_FOR_IO:
        if (steppingHolds()) {
            break;
        }
        if (emcStatus->io.status == RCS_STATUS::ERROR) {
            // emcOperatorError(0, "error in IO controller");
            emcStatus->task.execState = EMC_TASK_EXEC::ERROR;
        } else if (emcStatus->io.status == RCS_STATUS::DONE) {
            emcStatus->task.execState = EMC_TASK_EXEC::DONE;
            emcTaskEager = 1;
        }
        break;

    case EMC_TASK_EXEC::WAITING_FOR_MOTION_AND_IO:
        if (steppingHolds()) {
            break;
        }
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
        if (steppingHolds()) { // not sure
            break;
        }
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
        if (steppingHolds()) {
            break;
        }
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
        if (steppingHolds()) {
            break;
        }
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
        if (steppingHolds()) {
            break;
        }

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

    // Before ini_hal_init(): the linuxcnc script runs the HAL files as
    // soon as the inihal component is ready, and they may connect task's
    // pins.
    if (emcTaskHalInit(joints)) {
        log_error("{}: emcTaskHalInit failed\n", __PRETTY_FUNCTION__);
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
    emcTaskHalExit();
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
        // run control cycle, with at most one new command: a UI command
        // over NML takes precedence over a queued internal one. A UI
        // command whose serial task has not echoed yet is new. The echo is
        // set at the end of this cycle, so the planner sees each command
        // once, in the cycle it arrives, and handles it then: issues it,
        // queues it (MDI queue, interp_list) or refuses it. Nothing is
        // still being planned when the next one is read.
        if (emcCommand->serial_number != emcStatus->echo_serial_number) {
            if (0 != emcTaskPlan(emcCommand)) {
                taskPlanError = 1;
            }
        } else if (!internal_command_queue.empty()) {
            std::unique_ptr<NMLmsg> cmd = std::move(internal_command_queue.front());
            internal_command_queue.pop_front();
            // not reported through taskPlanError: that would flag the last
            // UI command as failed. emcTaskPlan() reports its own errors.
            if (0 != emcTaskPlan(cmd.get())) {
                log_debug(EMC_DEBUG_TASK_ISSUE, "internal command {} failed\n",
                          emcSymbolLookup(cmd->_type));
            }
        } else {
            if (0 != emcTaskPlan(nullptr)) {
                taskPlanError = 1;
            }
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
	emcTaskHalUpdate(*emcStatus);
	emcTaskHalCheckInputs(*emcStatus);

	// handle RCS_STAT_MSG base class members explicitly, since this
	// is not an NML_MODULE and they won't be set automatically

	// do task
	emcStatus->task.command_type = emcCommand->_type;
	emcStatus->task.echo_serial_number = emcCommand->serial_number;

	// do top level
	emcStatus->command_type = emcCommand->_type;
	emcStatus->echo_serial_number = emcCommand->serial_number;

	if (idleModePending
	    && (emcStatus->motion.traj.mode == idleMode
		|| etime() - idleModeSince > IDLE_MODE_TIMEOUT)) {
	    idleModePending = false;
	}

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
                   emcStatus->task.interpState == EMC_TASK_INTERP::IDLE &&
                   taskRun == TaskRun::NONE && !idleModePending) {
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
