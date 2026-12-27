#!/usr/bin/env python3

# LinuxCNC starts with the tool and the length offset it was stopped with,
# before the machine is turned on.  The arguments are the expected tool
# number, Z offset and G-code, and the MDI commands to leave behind.

import linuxcnc
import linuxcnc_util
import sys
import time

args = sys.argv[3:]     # after -ini FILE
tool, zoffset, gcode = int(args[0]), float(args[1]), int(args[2])

c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()
l = linuxcnc_util.LinuxCNC(command=c, status=s, error=e)
l.wait_for_linuxcnc_startup()

want = (tool, zoffset, True, linuxcnc.STATE_ESTOP)
end = time.time() + 5
while True:
    s.poll()
    got = (s.tool_in_spindle, s.tool_offset[2], gcode in s.gcodes, s.task_state)
    if got == want or time.time() > end:
        break
    time.sleep(0.01)
print("tool, z offset, G%g active, state: %s, expected %s" % (gcode / 10, got, want))
if got != want:
    sys.exit(1)

if len(args) > 3:
    c.state(linuxcnc.STATE_ESTOP_RESET)
    c.state(linuxcnc.STATE_ON)
    c.mode(linuxcnc.MODE_MDI)
    c.wait_complete()
    for code in args[3:]:
        c.mdi(code)
        if c.wait_complete() != linuxcnc.RCS_DONE:
            print("failed:", code)
            sys.exit(1)
