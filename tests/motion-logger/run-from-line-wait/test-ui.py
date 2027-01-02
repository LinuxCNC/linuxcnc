#!/usr/bin/env python3
# Run-from-line with a remapped code whose subroutine waits (M66): issue #246.
# Then a run from line that stops on an error in a skipped line: issue #5080.
import linuxcnc, linuxcnc_util, sys, time
c = linuxcnc.command(); s = linuxcnc.stat()
l = linuxcnc_util.LinuxCNC(command=c, status=s)

def wait_done():
    if c.wait_complete(30) == -1:
        sys.exit("timeout waiting for the command")
    start = time.time()
    while time.time() - start < 30:
        s.poll()
        if s.interp_state == linuxcnc.INTERP_IDLE and s.exec_state == linuxcnc.EXEC_DONE:
            return
        time.sleep(0.1)
    sys.exit("timeout waiting for idle")

c.state(linuxcnc.STATE_ESTOP_RESET)
c.state(linuxcnc.STATE_ON)
l.wait_for_machine_on()
c.mode(linuxcnc.MODE_AUTO)
c.program_open('test.ngc')
c.auto(linuxcnc.AUTO_RUN, 2)
wait_done()

c.program_open('error.ngc')
c.auto(linuxcnc.AUTO_RUN, 3)
wait_done()
c.mode(linuxcnc.MODE_MDI)
c.mdi('G0 X[3 + #<_task_skipping>]')
wait_done()
