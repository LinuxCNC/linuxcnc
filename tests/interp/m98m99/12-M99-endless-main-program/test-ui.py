#!/usr/bin/env python3

import linuxcnc
import hal

import time
import sys


#
# connect to LinuxCNC
#

c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()


#
# Come out of E-stop, turn the machine on, home, and switch to Auto mode.
#

c.state(linuxcnc.STATE_ESTOP_RESET)
c.state(linuxcnc.STATE_ON)
c.mode(linuxcnc.MODE_AUTO)


#
# run the .ngc test file, starting from the special line
#

c.program_open('test.ngc')
c.auto(linuxcnc.AUTO_RUN, 4)
c.wait_complete()


#
# a program that aborts in the second of five M98 turns starts with all
# five again, every time
#

def message():
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        m = e.poll()
        if m and "Unexpected realtime delay" not in m[1]: return m[1].strip()
        time.sleep(0.01)
    return "no message"

while e.poll(): pass
c.program_open('abort.ngc')
for start in range(1, 4):
    c.auto(linuxcnc.AUTO_RUN, 0)
    got = message()
    print("start %d: %s" % (start, got))
    if got != "stopped in turn 2.000000": sys.exit(1)
    c.wait_complete()

sys.exit(0)
